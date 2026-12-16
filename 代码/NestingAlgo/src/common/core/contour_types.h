#pragma once

#include "../../3rd/nlohmann/json.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace common {

struct Point {
    double x = 0.0;
    double y = 0.0;
};

struct Polyline {
    std::string layer;
    std::vector<Point> vertices;
};

struct ContourDocument {
    std::vector<Polyline> outer_contours;
    std::vector<Polyline> holes;
    nlohmann::ordered_json geometry;
};

enum class SourceKind {
    LocalPath,
    Url
};

struct DxfAccessDescriptor {
    SourceKind kind = SourceKind::LocalPath;
    std::string location;
    std::string authorized_url;
    std::string canonical_path;
    std::vector<std::string> allowed_dxf_domains;
    bool https_download_enabled = false;
    std::string https_ca_cert_path;
    std::string task_id;
    std::string request_hash;
    std::string morder_no;
    std::size_t max_bytes = 1024 * 1024;
    std::size_t download_timeout_seconds = 5;
};

}  // namespace common

namespace contour {

using Point = common::Point;
using Polyline = common::Polyline;
using ContourDocument = common::ContourDocument;
using SourceKind = common::SourceKind;
using DxfAccessDescriptor = common::DxfAccessDescriptor;

struct ParsedContourPath {
    Polyline polyline;
    nlohmann::ordered_json primitives = nlohmann::ordered_json::array();
};

}  // namespace contour