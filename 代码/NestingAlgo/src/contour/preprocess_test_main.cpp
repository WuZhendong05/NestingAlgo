#include "dxf_parser_adapter.h"
#include "entity_dedup.h"
#include "entity_gap_close.h"
#include "entity_intersect_truncate.h"
#include "contour_model.h"
#include "contour_normalizer.h"
#include "semantic_contour_utils.h"
#include "topology_builder.h"

#include <cstdlib>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::filesystem::path path_from_utf8(const std::string &text) {
#ifdef _WIN32
#if defined(__cpp_lib_char8_t)
    return std::filesystem::path(reinterpret_cast<const char8_t*>(text.c_str()));
#else
    return std::filesystem::u8path(text);
#endif
#else
    return std::filesystem::path(text);
#endif
}

std::string read_text_file(const std::filesystem::path &path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return {};
    }
    std::ostringstream ss;
    ss << input.rdbuf();
    return ss.str();
}

std::size_t count_total_primitives(const std::vector<contour::ParsedContourPath> &paths) {
    std::size_t total = 0;
    for (const auto &path : paths) {
        if (path.primitives.is_array()) {
            total += path.primitives.size();
        }
    }
    return total;
}

void print_dedup_stats(const char *label, const contour::EntityDedupStats &stats) {
    std::cout << "[" << label << "]\n";
    std::cout << "  input_count:            " << stats.input_count << '\n';
    std::cout << "  removed_zero_length:    " << stats.removed_zero_length << '\n';
    std::cout << "  removed_exact:          " << stats.removed_exact << '\n';
    std::cout << "  removed_reverse:        " << stats.removed_reverse << '\n';
    std::cout << "  removed_near:           " << stats.removed_near << '\n';
    std::cout << "  removed_collinear:      " << stats.removed_collinear << '\n';
    std::cout << "  output_count:           " << stats.output_count << '\n';
}

void print_intersect_stats(const contour::EntityIntersectStats &stats) {
    std::cout << "[intersect_truncate]\n";
    std::cout << "  input_count:            " << stats.input_count << '\n';
    std::cout << "  output_count:           " << stats.output_count << '\n';
    std::cout << "  intersects:             " << stats.intersects << '\n';
    std::cout << "  overlaps_removed:       " << stats.overlaps_removed << '\n';
    std::cout << "  segments_after:         " << stats.segments_after << '\n';
}

/* ---- DXF export helpers (mirrors sheet_artifact_export.cpp) ---- */

void append_dxf_pair(std::ostringstream &dxf, int code, const char *value) {
    dxf << code << "\r\n" << value << "\r\n";
}

void append_dxf_pair(std::ostringstream &dxf, int code, int value) {
    dxf << code << "\r\n" << value << "\r\n";
}

void append_dxf_pair(std::ostringstream &dxf, int code, double value) {
    dxf << code << "\r\n" << std::setprecision(17) << value << "\r\n";
}

void append_dxf_header(std::ostringstream &dxf) {
    append_dxf_pair(dxf, 0, "SECTION");
    append_dxf_pair(dxf, 2, "HEADER");
    append_dxf_pair(dxf, 9, "$ACADVER");
    append_dxf_pair(dxf, 1, "AC1009");
    append_dxf_pair(dxf, 9, "$INSUNITS");
    append_dxf_pair(dxf, 70, 4);
    append_dxf_pair(dxf, 0, "ENDSEC");
}

void append_ltype_record(std::ostringstream &dxf, const char *name) {
    append_dxf_pair(dxf, 0, "LTYPE");
    append_dxf_pair(dxf, 2, name);
    append_dxf_pair(dxf, 70, 0);
    append_dxf_pair(dxf, 3, "Solid line");
    append_dxf_pair(dxf, 72, 65);
    append_dxf_pair(dxf, 73, 0);
    append_dxf_pair(dxf, 40, 0.0);
}

void append_layer_record(std::ostringstream &dxf, const char *name, int color) {
    append_dxf_pair(dxf, 0, "LAYER");
    append_dxf_pair(dxf, 2, name);
    append_dxf_pair(dxf, 70, 0);
    append_dxf_pair(dxf, 62, color);
    append_dxf_pair(dxf, 6, "CONTINUOUS");
}

void append_dxf_tables(std::ostringstream &dxf, const std::vector<std::string> &layer_names) {
    append_dxf_pair(dxf, 0, "SECTION");
    append_dxf_pair(dxf, 2, "TABLES");

    append_dxf_pair(dxf, 0, "TABLE");
    append_dxf_pair(dxf, 2, "LTYPE");
    append_dxf_pair(dxf, 70, 1);
    append_ltype_record(dxf, "CONTINUOUS");
    append_dxf_pair(dxf, 0, "ENDTAB");

    append_dxf_pair(dxf, 0, "TABLE");
    append_dxf_pair(dxf, 2, "LAYER");
    append_dxf_pair(dxf, 70, static_cast<int>(layer_names.size()));
    int color = 7;
    for (const auto &name : layer_names) {
        append_layer_record(dxf, name.c_str(), color);
        color = (color % 7) + 1;
    }
    append_dxf_pair(dxf, 0, "ENDTAB");

    append_dxf_pair(dxf, 0, "ENDSEC");
}

void append_polyline(std::ostringstream &dxf,
                     const std::vector<contour::Point> &vertices,
                     bool closed,
                     const char *layer) {
    if (vertices.empty()) {
        return;
    }
    append_dxf_pair(dxf, 0, "POLYLINE");
    append_dxf_pair(dxf, 8, layer);
    append_dxf_pair(dxf, 66, 1);
    append_dxf_pair(dxf, 70, closed ? 1 : 0);
    append_dxf_pair(dxf, 10, 0.0);
    append_dxf_pair(dxf, 20, 0.0);
    append_dxf_pair(dxf, 30, 0.0);
    for (const auto &pt : vertices) {
        append_dxf_pair(dxf, 0, "VERTEX");
        append_dxf_pair(dxf, 8, layer);
        append_dxf_pair(dxf, 70, 32);
        append_dxf_pair(dxf, 10, pt.x);
        append_dxf_pair(dxf, 20, pt.y);
        append_dxf_pair(dxf, 30, 0.0);
    }
    append_dxf_pair(dxf, 0, "SEQEND");
    append_dxf_pair(dxf, 8, layer);
}

bool write_dxf_file(const std::filesystem::path &output_path,
                    const std::vector<contour::ParsedContourPath> &paths) {
    /* Collect unique layer names */
    std::vector<std::string> layers;
    for (const auto &path : paths) {
        const auto &layer = path.polyline.layer;
        if (layer.empty()) {
            continue;
        }
        bool found = false;
        for (const auto &existing : layers) {
            if (existing == layer) { found = true; break; }
        }
        if (!found) {
            layers.push_back(layer);
        }
    }
    if (layers.empty()) {
        layers.push_back("0");
    }

    std::ostringstream dxf;
    append_dxf_header(dxf);
    append_dxf_tables(dxf, layers);

    append_dxf_pair(dxf, 0, "SECTION");
    append_dxf_pair(dxf, 2, "ENTITIES");

    for (const auto &path : paths) {
        const auto &vertices = path.polyline.vertices;
        if (vertices.empty()) {
            continue;
        }
        const bool closed = vertices.size() > 1 &&
            contour::semantic_contour::same_point(vertices.front(), vertices.back());
        const char *layer = path.polyline.layer.empty() ? "0" : path.polyline.layer.c_str();
        append_polyline(dxf, vertices, closed, layer);
    }

    append_dxf_pair(dxf, 0, "ENDSEC");
    append_dxf_pair(dxf, 0, "EOF");

    std::ofstream output(output_path, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) {
        return false;
    }
    output << dxf.str();
    return output.good();
}

}  // namespace

int main(int argc, char *argv[]) {
    if (argc < 2 || argc > 3) {
        std::cerr << "Usage: preprocess_test <input.dxf> [output.dxf]\n";
        std::cerr << "  Default output directory: dxf/test_dxf/\n";
        return 1;
    }

    const auto input_path = path_from_utf8(argv[1]);

    /* Resolve output path: explicit arg or default to dxf/test_dxf/ */
    std::filesystem::path output_path;
    if (argc == 3) {
        output_path = path_from_utf8(argv[2]);
    } else {
        output_path = path_from_utf8("dxf/test_dxf");
        output_path /= input_path.stem();
        output_path += "_preprocessed.dxf";
    }

    /* Ensure output directory exists */
    {
        const auto parent = output_path.parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
        }
    }

    /* Step 0: Read input DXF as text */
    const auto source = read_text_file(input_path);
    if (source.empty()) {
        std::cerr << "Error: failed to read input file or file is empty: " << input_path << '\n';
        return 1;
    }
    std::cout << "Input file: " << input_path << " (" << source.size() << " bytes)\n\n";

    /* Step 1: Parse DXF */
    std::string parse_error;
    auto paths = contour::parse_dxf(source, &parse_error);
    if (!parse_error.empty()) {
        std::cerr << "Error: parse_dxf failed: " << parse_error << '\n';
        return 1;
    }
    if (paths.empty()) {
        std::cerr << "Error: no contour geometry extracted from DXF source\n";
        return 1;
    }
    std::cout << "[parse_dxf]\n";
    std::cout << "  paths:                  " << paths.size() << '\n';
    std::cout << "  total_primitives:       " << count_total_primitives(paths) << '\n';

    /* Step 2: Close only sub-0.01 endpoint gaps before overlap processing. */
    contour::GapCloseStats gap_stats;
    paths = contour::close_gaps_in_paths(paths, {}, &gap_stats);
    std::cout << '\n';
    std::cout << "[gap_close]\n";
    std::cout << "  gaps_closed:            " << gap_stats.gaps_closed << '\n';
    std::cout << "  vertices_merged:        " << gap_stats.vertices_merged << '\n';

    /* Step 3: First dedup pass */
    contour::EntityDedupStats dedup1_stats;


    paths = contour::dedup_contour_paths(paths, {}, &dedup1_stats);
    std::cout << '\n';
    print_dedup_stats("dedup_pass_1", dedup1_stats);

    /* Step 4: Intersect + truncate */
    contour::EntityIntersectStats intersect_stats;
    paths = contour::intersect_truncate_paths(paths, {}, &intersect_stats);
    std::cout << '\n';
    print_intersect_stats(intersect_stats);

    /* Step 5: Second dedup pass */
    contour::EntityDedupStats dedup2_stats;
    paths = contour::dedup_contour_paths(paths, {}, &dedup2_stats);
    std::cout << '\n';
    print_dedup_stats("dedup_pass_2", dedup2_stats);

    /* Step 6: Build topology + normalize winding */
    contour::ContourDocument document;
    try {
        document = contour::build_topology(paths);
    } catch (const std::exception &ex) {
        std::cerr << "Error: topology build failed: " << ex.what() << '\n';
        return 1;
    } catch (...) {
        std::cerr << "Error: topology build failed: unknown error\n";
        return 1;
    }
    document = contour::normalize_document(std::move(document));

    std::cout << "\n[topology]\n";
    std::cout << "  outer_contours:         " << document.outer_contours.size() << '\n';
    std::cout << "  holes:                  " << document.holes.size() << '\n';

    /* Summary */
    std::cout << "\n[summary]\n";
    std::cout << "  final_paths:            " << paths.size() << '\n';
    std::cout << "  final_primitives:       " << count_total_primitives(paths) << '\n';

    /* Step 6: Export preprocessed DXF */
    if (!write_dxf_file(output_path, paths)) {
        std::cerr << "Error: failed to write output DXF: " << output_path << '\n';
        return 1;
    }
    std::cout << "\nOutput written to: " << output_path << '\n';
    return 0;
}
