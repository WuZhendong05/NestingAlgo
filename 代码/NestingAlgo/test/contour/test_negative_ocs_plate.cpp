#include "../../src/contour/contour_worker_main.h"
#include "../../src/contour/contour_cache_store.h"
#include "fixtures/negative_ocs_plate.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

int main(int argc, char **argv) {
    namespace fs = std::filesystem;
    const auto scratch = fs::temp_directory_path() / ("negative_ocs_plate_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        fs::create_directories(scratch);
        const auto input = scratch / "negative_ocs_plate.dxf";
        const std::string source = kNegativeOcsPlateDxf;
        {
            std::ofstream file(input, std::ios::binary);
            file << source;
            if (!file) throw std::runtime_error("failed to write DXF fixture");
        }
        // A valid old cache can contain the wrong shape; CRC/positive bounds alone
        // must not let it bypass the current OCS parser after an upgrade.
        contour::ContourDocument stale;
        stale.outer_contours.push_back({"", {{0, 0}, {10, 0}, {10, 10}, {0, 10}, {0, 0}}});
        contour::ContourCacheStore(scratch).put(source, stale);
        contour::DxfAccessDescriptor descriptor;
        descriptor.kind = contour::SourceKind::LocalPath;
        descriptor.location = input.string();
        std::string id, error;
        for (int pass = 0; pass < 2; ++pass) {
            if (contour::run_contour_worker(descriptor, false, scratch.string(), &id, &error) != 0)
                throw std::runtime_error(error);
            const auto doc = contour::ContourCacheStore(scratch).load_by_id(id);
            if (!doc || doc->outer_contours.size() != 1 || doc->holes.size() != 6)
                throw std::runtime_error("expected one outer and six holes, including on cache reuse");
            if (doc->geometry.value("processingRevision", 0) != 2)
                throw std::runtime_error("stale geometry cache was not rebuilt");
            if (argc > 1) {
                std::ofstream output(argv[1]);
                output << doc->geometry.dump();
                if (!output) throw std::runtime_error("failed to write editor fixture");
            }
        }
        fs::remove_all(scratch);
        std::cout << "PASS: negative OCS plate, stale-cache rebuild and cache reuse\n";
        return 0;
    } catch (const std::exception &ex) {
        fs::remove_all(scratch);
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
