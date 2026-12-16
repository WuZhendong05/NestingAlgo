#pragma once

#include "core/server_config.hpp"

namespace http {

using HttpSecurityConfig = common::HttpSecurityConfig;
using ContourRuntimeConfig = common::ContourRuntimeConfig;
using HttpServerConfig = common::HttpServerConfig;
using HttpServerConfigLoadResult = common::HttpServerConfigLoadResult;

inline std::filesystem::path default_http_config_path() {
    return common::default_server_config_path();
}

inline std::filesystem::path resolve_http_config_path(const std::filesystem::path &program_path) {
    return common::resolve_server_config_path(program_path);
}

inline HttpServerConfigLoadResult load_http_server_config(const std::filesystem::path &config_path) {
    return common::load_server_config(config_path);
}

inline bool http_api_key_auth_enabled(const HttpServerConfig &config) {
    return common::server_api_key_auth_enabled(config);
}

inline bool http_api_key_matches(const HttpServerConfig &config, const std::string &provided_key) {
    return common::server_api_key_matches(config, provided_key);
}

}  // namespace http
