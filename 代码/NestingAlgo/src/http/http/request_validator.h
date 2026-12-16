#pragma once

#include "../../common/core/server_config.hpp"
#include "../schedule/http_model.h"

#include <string>

namespace http {

struct RequestValidationError {
	std::string http_status = "400 Bad Request";
	std::string code = "INVALID_REQUEST";
	std::string reason;
	std::string field;
	std::string value;
};

HttpRequest parse_http_request(const std::string &raw);
bool validate_request(const HttpRequest &request, const common::HttpServerConfig &config, std::string *error);
bool normalize_task_submission_request(
	const HttpRequest &request,
	const common::HttpServerConfig &config,
	NormalizedTaskSubmission *submission,
	RequestValidationError *error);

}  // namespace http