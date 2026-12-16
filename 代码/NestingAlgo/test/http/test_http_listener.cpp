#include "../../src/http/http/http_server_adapter.h"

#include <httplib.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <system_error>

using namespace http;

namespace {

int fail(const char *message) {
    std::cerr << message << '\n';
    return EXIT_FAILURE;
}

void add_cors_headers(httplib::Response &response) {
    response.set_header("Access-Control-Allow-Origin", "*");
    response.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    response.set_header("Access-Control-Allow-Headers", "Content-Type, X-Api-Key, Authorization, Accept, Origin, X-Requested-With");
    response.set_header("Access-Control-Max-Age", "86400");
}

std::filesystem::path write_temp_dxf() {
    const auto suffix = std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto path = std::filesystem::temp_directory_path() / ("http_listener_" + suffix + ".dxf");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << "0\nSECTION\n2\nENTITIES\n0\nENDSEC\n0\nEOF\n";
    return path;
}

std::filesystem::path repo_dxf_path() {
    return std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "dxf" / "contour_1.dxf";
}

std::string escape_json_string(std::string value) {
    std::string escaped;
    escaped.reserve(value.size() + 8);
    for (char ch : value) {
        switch (ch) {
            case '\\': escaped += "\\\\"; break;
            case '"': escaped += "\\\""; break;
            case '\n': escaped += "\\n"; break;
            case '\r': escaped += "\\r"; break;
            case '\t': escaped += "\\t"; break;
            default: escaped.push_back(ch); break;
        }
    }
    return escaped;
}

std::string build_raw_request(const httplib::Request &request) {
    std::ostringstream raw;
    raw << request.method << ' ' << request.path << " HTTP/1.1\r\n";
    for (const auto &header : request.headers) {
        raw << header.first << ": " << header.second << "\r\n";
    }
    if (!request.body.empty() && !request.has_header("Content-Type")) {
        raw << "Content-Type: application/json\r\n";
    }
    raw << "\r\n" << request.body;
    return raw.str();
}

void apply_adapter_response(const std::string &raw_response, httplib::Response &response) {
    const auto separator = raw_response.find('\n');
    const auto status_line = raw_response.substr(0, separator);
    std::istringstream status_stream(status_line);
    status_stream >> response.status;
    if (response.status <= 0) {
        response.status = 500;
    }

    const auto body = separator == std::string::npos ? std::string{} : raw_response.substr(separator + 1);
    const auto content_type = !body.empty() && (body.front() == '{' || body.front() == '[') ? "application/json" : "text/plain";
    response.set_content(body, content_type);
    add_cors_headers(response);
}

}  // namespace

int main() {
    const auto temp_dxf = write_temp_dxf();
    const auto drawing_url = temp_dxf.generic_string();
    HttpServerConfig config;
    config.security.api_key = "token";
    HttpServerAdapter adapter(config);
    httplib::Server server;
    server.Post("/nest", [&](const httplib::Request &request, httplib::Response &response) {
        apply_adapter_response(adapter.handle_request(build_raw_request(request)), response);
    });
    server.Options("/tasks/:taskId", [&](const httplib::Request &request, httplib::Response &response) {
        apply_adapter_response(adapter.handle_request(build_raw_request(request)), response);
    });
    server.Get("/tasks/:taskId", [&](const httplib::Request &request, httplib::Response &response) {
        apply_adapter_response(adapter.handle_request(build_raw_request(request)), response);
    });
    server.Options("/nest", [&](const httplib::Request &request, httplib::Response &response) {
        apply_adapter_response(adapter.handle_request(build_raw_request(request)), response);
    });
    server.Options("/tasks/:taskId/cancel", [&](const httplib::Request &request, httplib::Response &response) {
        apply_adapter_response(adapter.handle_request(build_raw_request(request)), response);
    });

    const auto port = server.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        return fail("failed to bind listener");
    }

    std::thread server_thread([&]() {
        server.listen_after_bind();
    });

    server.wait_until_ready();

    {
        httplib::Client client("127.0.0.1", port);
        client.set_connection_timeout(2, 0);
        client.set_read_timeout(2, 0);

        const httplib::Headers headers = {
            {"X-Api-Key", "token"},
        };

        std::ostringstream body;
        body
            << "{\"taskId\":\"task-1\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":3000,\"width\":1500,\"height\":14,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
            << "\"productionOrders\":[{\"morderNo\":\"PO-001\",\"materialSpecification\":\"Model-A\",\"planarGraphKey\":\"" << drawing_url << "\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T15\",\"toolHolderModel\":\"BT40\",\"overhangLength\":50,\"effectiveLength\":45,\"cuttingEdgeLength\":20},{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T67\",\"toolHolderModel\":\"BT40\",\"overhangLength\":60,\"effectiveLength\":55,\"cuttingEdgeLength\":25}]}]}";
        const auto submitted = client.Post("/nest", headers, body.str(), "application/json");
        if (!submitted || (submitted->status != 200 && submitted->status != 202)) {
            std::error_code ec;
            std::filesystem::remove(temp_dxf, ec);
            server.stop();
            server_thread.join();
            return fail("listener should accept a nest request");
        }

        const auto lookup = client.Get("/tasks/task-1", {{"X-Api-Key", "token"}});
        if (!lookup || lookup->status != 200 || lookup->body.find("\"taskId\":\"task-1\"") == std::string::npos) {
            std::error_code ec;
            std::filesystem::remove(temp_dxf, ec);
            server.stop();
            server_thread.join();
            return fail("listener should serve task lookup over HTTP");
        }

        const auto local_dxf = repo_dxf_path();
        const auto local_drawing_url = escape_json_string(local_dxf.string());
        const httplib::Headers local_headers = {
            {"X-Api-Key", "token"},
        };
        std::ostringstream local_body;
        local_body
            << "{\"taskId\":\"task-2\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":3000,\"width\":1500,\"height\":14,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
            << "\"productionOrders\":[{\"morderNo\":\"PO-002\",\"materialSpecification\":\"Model-B\",\"planarGraphKey\":\"" << local_drawing_url << "\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T15\",\"toolHolderModel\":\"BT40\",\"overhangLength\":50,\"effectiveLength\":45,\"cuttingEdgeLength\":20},{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T67\",\"toolHolderModel\":\"BT40\",\"overhangLength\":60,\"effectiveLength\":55,\"cuttingEdgeLength\":25}]}]}";
        const auto local_submitted = client.Post("/nest", local_headers, local_body.str(), "application/json");
        if (!local_submitted || (local_submitted->status != 200 && local_submitted->status != 202)) {
            std::error_code ec;
            std::filesystem::remove(temp_dxf, ec);
            server.stop();
            server_thread.join();
            return fail("listener should accept a local DXF request");
        }

        const auto local_lookup = client.Get("/tasks/task-2", {{"X-Api-Key", "token"}});
        if (!local_lookup || local_lookup->status != 200 || local_lookup->body.find("\"taskId\":\"task-2\"") == std::string::npos) {
            std::error_code ec;
            std::filesystem::remove(temp_dxf, ec);
            server.stop();
            server_thread.join();
            return fail("listener should serve local DXF task lookup over HTTP");
        }

        const auto preflight = client.Options("/nest", {
            {"Origin", "file://"},
            {"Access-Control-Request-Method", "POST"},
            {"Access-Control-Request-Headers", "content-type,x-api-key"}
        });
        if (!preflight || preflight->status != 204 || preflight->get_header_value("Access-Control-Allow-Origin") != "*") {
            std::error_code ec;
            std::filesystem::remove(temp_dxf, ec);
            server.stop();
            server_thread.join();
            return fail("listener should answer CORS preflight");
        }

        const auto task_preflight = client.Options("/tasks/task-1", {
            {"Origin", "http://127.0.0.1:5510"},
            {"Access-Control-Request-Method", "GET"},
            {"Access-Control-Request-Headers", "x-api-key"}
        });
        if (!task_preflight || task_preflight->status != 204 || task_preflight->get_header_value("Access-Control-Allow-Origin") != "*") {
            std::error_code ec;
            std::filesystem::remove(temp_dxf, ec);
            server.stop();
            server_thread.join();
            return fail("listener should answer task lookup preflight");
        }
    }

    {
        HttpServerConfig gzip_config;
        gzip_config.security.api_key = "token";
        gzip_config.gzip_enabled = true;
        HttpServerAdapter gzip_adapter(gzip_config);
        httplib::Server gzip_server;
        gzip_server.set_compress(gzip_config.gzip_enabled);
        gzip_server.Post("/nest", [&](const httplib::Request &request, httplib::Response &response) {
            apply_adapter_response(gzip_adapter.handle_request(build_raw_request(request)), response);
        });

        const auto gzip_port = gzip_server.bind_to_any_port("127.0.0.1");
        if (gzip_port <= 0) {
            std::error_code ec;
            std::filesystem::remove(temp_dxf, ec);
            server.stop();
            server_thread.join();
            return fail("failed to bind gzip listener");
        }

        std::thread gzip_server_thread([&]() {
            gzip_server.listen_after_bind();
        });

        gzip_server.wait_until_ready();

        httplib::Client gzip_client("127.0.0.1", gzip_port);
        gzip_client.set_connection_timeout(2, 0);
        gzip_client.set_read_timeout(2, 0);
        gzip_client.set_decompress(false);

        const httplib::Headers gzip_headers = {
            {"X-Api-Key", "token"},
            {"Accept-Encoding", "gzip"},
        };

        std::ostringstream gzip_body;
        gzip_body
            << "{\"taskId\":\"task-3\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":3000,\"width\":1500,\"height\":14,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
            << "\"productionOrders\":[{\"morderNo\":\"PO-003\",\"materialSpecification\":\"Model-C\",\"planarGraphKey\":\"" << drawing_url << "\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T15\",\"toolHolderModel\":\"BT40\",\"overhangLength\":50,\"effectiveLength\":45,\"cuttingEdgeLength\":20},{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T67\",\"toolHolderModel\":\"BT40\",\"overhangLength\":60,\"effectiveLength\":55,\"cuttingEdgeLength\":25}]}]}";

        const auto gzip_submitted = gzip_client.Post("/nest", gzip_headers, gzip_body.str(), "application/json");
        if (!gzip_submitted || (gzip_submitted->status != 200 && gzip_submitted->status != 202) ||
            gzip_submitted->get_header_value("Content-Encoding") != "gzip" ||
            gzip_submitted->body.size() < 2 ||
            static_cast<unsigned char>(gzip_submitted->body[0]) != 0x1f ||
            static_cast<unsigned char>(gzip_submitted->body[1]) != 0x8b) {
            std::error_code ec;
            std::filesystem::remove(temp_dxf, ec);
            gzip_server.stop();
            gzip_server_thread.join();
            server.stop();
            server_thread.join();
            return fail("gzip listener should return compressed response");
        }

        gzip_server.stop();
        gzip_server_thread.join();
    }

    {
        HttpServerConfig plain_config;
        plain_config.security.api_key = "token";
        plain_config.gzip_enabled = false;
        HttpServerAdapter plain_adapter(plain_config);
        httplib::Server plain_server;
        plain_server.set_compress(plain_config.gzip_enabled);
        plain_server.Post("/nest", [&](const httplib::Request &request, httplib::Response &response) {
            apply_adapter_response(plain_adapter.handle_request(build_raw_request(request)), response);
        });

        const auto plain_port = plain_server.bind_to_any_port("127.0.0.1");
        if (plain_port <= 0) {
            std::error_code ec;
            std::filesystem::remove(temp_dxf, ec);
            plain_server.stop();
            server.stop();
            server_thread.join();
            return fail("failed to bind plain listener");
        }

        std::thread plain_server_thread([&]() {
            plain_server.listen_after_bind();
        });

        plain_server.wait_until_ready();

        httplib::Client plain_client("127.0.0.1", plain_port);
        plain_client.set_connection_timeout(2, 0);
        plain_client.set_read_timeout(2, 0);
        plain_client.set_decompress(false);

        const httplib::Headers plain_headers = {
            {"X-Api-Key", "token"},
            {"Accept-Encoding", "gzip"},
        };

        std::ostringstream plain_body;
        plain_body
            << "{\"taskId\":\"task-4\",\"triggerType\":\"1\",\"timeoutSeconds\":300,\"sheets\":[{\"sheetId\":\"sheet-001\",\"sizeType\":\"S1\",\"utilization\":0.9,\"partSpacing\":11,\"length\":3000,\"width\":1500,\"height\":14,\"material\":\"Q235\",\"marginTop\":20,\"marginBottom\":20,\"marginLeft\":15,\"marginRight\":15}],"
            << "\"productionOrders\":[{\"morderNo\":\"PO-004\",\"materialSpecification\":\"Model-D\",\"planarGraphKey\":\"" << drawing_url << "\",\"panelMaterialCode\":\"Q235\",\"quantity\":1,\"marginX\":2.0,\"marginY\":2.0,\"pbToolList\":[{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T15\",\"toolHolderModel\":\"BT40\",\"overhangLength\":50,\"effectiveLength\":45,\"cuttingEdgeLength\":20},{\"equipmentNo\":\"CNC-01\",\"toolName\":\"T67\",\"toolHolderModel\":\"BT40\",\"overhangLength\":60,\"effectiveLength\":55,\"cuttingEdgeLength\":25}]}]}";

        const auto plain_submitted = plain_client.Post("/nest", plain_headers, plain_body.str(), "application/json");
        if (!plain_submitted || (plain_submitted->status != 200 && plain_submitted->status != 202) ||
            !plain_submitted->get_header_value("Content-Encoding").empty() ||
            (plain_submitted->body.size() >= 2 &&
             static_cast<unsigned char>(plain_submitted->body[0]) == 0x1f &&
             static_cast<unsigned char>(plain_submitted->body[1]) == 0x8b)) {
            std::error_code ec;
            std::filesystem::remove(temp_dxf, ec);
            plain_server.stop();
            plain_server_thread.join();
            server.stop();
            server_thread.join();
            return fail("gzip disabled listener should return plain response");
        }

        plain_server.stop();
        plain_server_thread.join();
    }

    std::error_code ec;
    std::filesystem::remove(temp_dxf, ec);
    server.stop();
    server_thread.join();
    return EXIT_SUCCESS;
}
