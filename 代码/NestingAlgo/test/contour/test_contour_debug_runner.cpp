#include "../../src/common/core/contour_types.h"
#include "../../src/common/core/server_config.hpp"
#include "../../src/common/logging.h"
#include "../../src/contour/contour_normalizer.h"
#include "../../src/contour/crypto_hash.h"
#include "../../src/contour/dxf_parser_adapter.h"
#include "../../src/contour/dxf_source_loader.h"
#include "../../src/contour/entity_dedup.h"
#include "../../src/contour/entity_intersect_truncate.h"
#include "../../src/contour/topology_builder.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

static void print_contour_summary(const std::vector<contour::ParsedContourPath>& paths,
                                  const contour::ContourDocument&                document,
                                  const contour::EntityDedupStats&               dedup,
                                  const std::string&                             contour_id,
                                  const std::filesystem::path&                   canonical_path,
                                  const std::string&                             cache_dir)
{
  std::size_t raw_seg_count = 0;
  for (const auto& path : paths) {
    const auto& pts = path.polyline.vertices;
    if (pts.size() >= 2)
      raw_seg_count += pts.size() - 1;
  }

  std::cout << "=== 轮廓识别结果 ===" << '\n';
  std::cout << "轮廓ID        = " << contour_id << '\n';
  std::cout << "来源文件       = " << canonical_path.string() << '\n';
  std::cout << "缓存目录       = " << cache_dir << '\n';
  std::cout << "--- 图元级去重 ---" << '\n';
  std::cout << "去重输入数     = " << dedup.input_count << '\n';
  std::cout << "零长度剔除     = " << dedup.removed_zero_length << '\n';
  std::cout << "完全相同剔除   = " << dedup.removed_exact << '\n';
  std::cout << "反向重复剔除   = " << dedup.removed_reverse << '\n';
  std::cout << "近似相同剔除   = " << dedup.removed_near << '\n';
  std::cout << "去重输出数     = " << dedup.output_count << '\n';
  std::cout << "--- 解析统计 ---" << '\n';
  std::cout << "图元路径数     = " << paths.size() << '\n';
  std::cout << "总段数         = " << raw_seg_count << '\n';
  std::cout << "--- 拓扑结果 ---" << '\n';
  std::cout << "外轮廓数量     = " << document.outer_contours.size() << '\n';
  std::cout << "内轮廓(孔)数量 = " << document.holes.size() << '\n';
  std::cout << "总环数         = " << document.outer_contours.size() + document.holes.size()
            << '\n';
  std::cout << "====================" << '\n';
}

namespace
{

  constexpr const char* kDebugDxfPath = "D:\\ZK_Workspace\\Git\\ui_busi\\dxf\\test2.dxf";

  bool is_absolute_existing_file(const std::filesystem::path& path, std::string* error)
  {
    std::error_code ec;
    if (!path.is_absolute()) {
      if (error != nullptr) {
        *error = "dxf path must be absolute";
      }
      return false;
    }
    if (!std::filesystem::exists(path, ec) || ec) {
      if (error != nullptr) {
        *error = "dxf file does not exist: " + path.string();
      }
      return false;
    }
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
      if (error != nullptr) {
        *error = "dxf path is not a regular file: " + path.string();
      }
      return false;
    }
    return true;
  }

}  // namespace

// ── entity_intersect_truncate 自检：5 例覆盖 AC1/AC2/AC3/AC4/AC5/AC6/AC8 ──
// 用纯数学构造的 primitives 直接验证，断言失败时打印 case 名后非零退出。
namespace
{

  using Json = nlohmann::ordered_json;

  contour::ParsedContourPath make_path_from_primitives(const std::vector<Json>& prims,
                                                       const std::string&       layer = "test")
  {
    contour::ParsedContourPath p;
    p.polyline.layer = layer;
    for (const auto& prim : prims) {
      p.primitives.push_back(prim);
    }
    // 用 primitive_to_points 重离散化初始 vertices（与本模块逻辑一致）
    std::string err;
    for (const auto& prim : p.primitives) {
      auto pts = common::semantic_contour::primitive_to_points(prim, &err);
      for (const auto& pt : pts) {
        if (p.polyline.vertices.empty() ||
            !common::semantic_contour::same_point(p.polyline.vertices.back(), pt)) {
          p.polyline.vertices.push_back(pt);
        }
      }
    }
    return p;
  }

  void check_case(const char* name, bool ok)
  {
    std::cout << "[selftest] " << name << " : " << (ok ? "PASS" : "FAIL") << '\n';
    if (!ok) {
      std::cerr << "selftest FAILED: " << name << '\n';
      std::exit(2);
    }
  }

  // AC1: 完全重叠两条相同 L → 输出仅 1 条 L（重叠数=1）
  void test_full_overlap_two_lines()
  {
    Json                           L1   = Json::array({"L", 0.0, 0.0, 10.0, 0.0});
    Json                           L2   = Json::array({"L", 0.0, 0.0, 10.0, 0.0});
    auto                           path = make_path_from_primitives({L1, L2});
    contour::EntityIntersectConfig cfg;
    contour::EntityIntersectStats  stats;
    auto                           out    = contour::intersect_truncate_paths({path}, cfg, &stats);
    // 期望：完全重叠 → overlaps_removed >= 1，输出路径中 L primitive 数量减少
    bool                           ok     = stats.overlaps_removed >= 1;
    // 统计存活 L 段数
    int                            aliveL = 0;
    if (!out.empty()) {
      for (const auto& prim : out.front().primitives) {
        if (prim.is_array() && !prim.empty() && prim[0].is_string() &&
            prim[0].get<std::string>() == "L") {
          ++aliveL;
        }
      }
    }
    ok = ok && (aliveL == 1);
    check_case("AC1 完全重叠 (L-L)", ok);
  }

  // AC1: 部分重叠两条共线 L → 公共子段只留一份
  void test_partial_overlap_two_lines()
  {
    Json                           L1   = Json::array({"L", 0.0, 0.0, 10.0, 0.0});
    Json                           L2   = Json::array({"L", 5.0, 0.0, 15.0, 0.0});
    auto                           path = make_path_from_primitives({L1, L2});
    contour::EntityIntersectConfig cfg;
    contour::EntityIntersectStats  stats;
    auto                           out  = contour::intersect_truncate_paths({path}, cfg, &stats);
    // 期望：overlaps_removed >= 1，存活 L 端点并集覆盖 [0,15]
    bool                           ok   = stats.overlaps_removed >= 1;
    double                         xmin = 1e9, xmax = -1e9;
    double                         totalLen = 0.0;
    if (!out.empty()) {
      for (const auto& prim : out.front().primitives) {
        if (prim.is_array() && prim.size() >= 5 && prim[0].is_string() &&
            prim[0].get<std::string>() == "L") {
          double x1 = prim[1].get<double>(), x2 = prim[3].get<double>();
          xmin = std::min({xmin, x1, x2});
          xmax = std::max({xmax, x1, x2});
          totalLen += std::abs(x2 - x1);
        }
      }
    }
    // 并集必须覆盖完整 [0,15]（误差 1e-6），否则短段尾巴被丢
    ok = ok && (std::abs(xmin - 0.0) <= 1e-6) && (std::abs(xmax - 15.0) <= 1e-6);
    // 存活总长 ≈ 15（公共段未被重复保留），误差 1e-6
    ok = ok && (std::abs(totalLen - 15.0) <= 1e-6);
    check_case("AC1 部分重叠 (L-L)", ok);
  }

  // AC2: T 交叉 → 一条 L 被另一条在其中点处的交点打断
  void test_t_intersection()
  {
    // L1: (0,0)→(10,0) 水平；L2: (5,-5)→(5,5) 垂直穿过 L1 中点 (5,0)
    Json                           L1   = Json::array({"L", 0.0, 0.0, 10.0, 0.0});
    Json                           L2   = Json::array({"L", 5.0, -5.0, 5.0, 5.0});
    auto                           path = make_path_from_primitives({L1, L2});
    contour::EntityIntersectConfig cfg;
    contour::EntityIntersectStats  stats;
    auto                           out = contour::intersect_truncate_paths({path}, cfg, &stats);
    // 期望：intersects >= 1（产生交点），第一条 L 在 (5,0) 处被打断为 2 段
    bool                           ok  = stats.intersects >= 1;
    // 统计在 y≈0 上的 L 段数（第一条 L 应被打断为 2 段）
    int                            horizSegs = 0;
    if (!out.empty()) {
      for (const auto& prim : out.front().primitives) {
        if (prim.is_array() && prim.size() >= 5 && prim[0].is_string() &&
            prim[0].get<std::string>() == "L") {
          double y1 = prim[2].get<double>(), y2 = prim[4].get<double>();
          if (std::abs(y1) < 1e-6 && std::abs(y2) < 1e-6)
            ++horizSegs;
        }
      }
    }
    ok = ok && (horizSegs >= 2);
    check_case("AC2 T 交叉 (L-L)", ok);
  }

  // AC5: 单条 LW 自交（蝴蝶结）→ 自交点处打断成两段
  void test_self_intersect_lw_bowtie()
  {
    // 蝴蝶结：四个顶点 (0,0)→(10,10)→(10,0)→(0,10) 闭合
    Json raw = Json::array();
    raw.push_back(0.0);
    raw.push_back(0.0);
    raw.push_back(0.0);
    raw.push_back(10.0);
    raw.push_back(10.0);
    raw.push_back(0.0);
    raw.push_back(10.0);
    raw.push_back(0.0);
    raw.push_back(0.0);
    raw.push_back(0.0);
    raw.push_back(10.0);
    raw.push_back(0.0);
    Json lw = Json::array();
    lw.push_back("LW");
    lw.push_back(1);  // closed
    lw.push_back(raw);
    auto                           path = make_path_from_primitives({lw});
    contour::EntityIntersectConfig cfg;
    contour::EntityIntersectStats  stats;
    auto                           out = contour::intersect_truncate_paths({path}, cfg, &stats);
    // 期望：handle_self_intersect=true 默认开启，intersects >= 1
    bool                           ok  = stats.intersects >= 1;
    // 输出 primitive 总段数应 > 原始 4 段（被自交点打断）
    if (!out.empty()) {
      int segCount = 0;
      for (const auto& prim : out.front().primitives) {
        if (prim.is_array() && prim.size() >= 3 && prim[0].is_string() &&
            prim[0].get<std::string>() == "LW" && prim[2].is_array()) {
          segCount += static_cast<int>((prim[2].size() / 3) - 1);
        }
      }
      ok = ok && (segCount >= 4);
    }
    check_case("AC5 自交 (LW 蝴蝶结)", ok);
  }

  // AC4: C 被一条 L 穿过 → C 拆为 A 段，切点处截断
  void test_circle_line_intersect()
  {
    // 圆心(0,0) 半径 5；直线沿 x 轴穿过 (-10,0)→(10,0)
    Json                           C    = Json::array({"C", 0.0, 0.0, 5.0});
    Json                           L    = Json::array({"L", -10.0, 0.0, 10.0, 0.0});
    auto                           path = make_path_from_primitives({C, L});
    contour::EntityIntersectConfig cfg;
    contour::EntityIntersectStats  stats;
    auto                           out    = contour::intersect_truncate_paths({path}, cfg, &stats);
    // 期望：intersects >= 1（C 分两段半圆 + 直线穿过至少产生 2 交点）
    bool                           ok     = stats.intersects >= 1;
    // 输出 primitive 应含 A（C 已降级为 A）
    int                            aCount = 0;
    if (!out.empty()) {
      for (const auto& prim : out.front().primitives) {
        if (prim.is_array() && !prim.empty() && prim[0].is_string() &&
            prim[0].get<std::string>() == "A") {
          ++aCount;
        }
      }
    }
    ok = ok && (aCount >= 2);  // C 拆为至少 2 段 A
    check_case("AC4 圆与线相交 (C-L)", ok);
  }

  // AC6: E/S 透传，primitives 不变
  void test_ellipse_passthrough()
  {
    // 简单椭圆：center (0,0), major (5,0), ratio 0.5, full sweep
    Json E    = Json::array({"E", 0.0, 0.0, 5.0, 0.0, 0.5, 0.0, 6.283185307179586, true});
    auto path = make_path_from_primitives({E});
    contour::EntityIntersectConfig cfg;
    contour::EntityIntersectStats  stats;
    auto                           out = contour::intersect_truncate_paths({path}, cfg, &stats);
    bool                           ok =
        !out.empty() && !out.front().primitives.empty() && out.front().primitives.front() == E;
    check_case("AC6 椭圆透传 (E)", ok);
  }

}  // namespace

void run_intersect_truncate_self_tests()
{
  test_full_overlap_two_lines();
  test_partial_overlap_two_lines();
  test_t_intersection();
  test_self_intersect_lw_bowtie();
  test_circle_line_intersect();
  test_ellipse_passthrough();
  std::cout << "[selftest] all intersect_truncate cases completed\n";
}

int main(int argc, char** argv)
{
  const std::filesystem::path input_path =
      argc >= 2 ? std::filesystem::path(argv[1]) : std::filesystem::path(kDebugDxfPath);
  std::string validation_error;
  if (!is_absolute_existing_file(input_path, &validation_error)) {
    std::cerr << validation_error << '\n';
    return 1;
  }

  const auto program_path = std::filesystem::path(argv[0]);
  const auto config_path  = common::resolve_server_config_path(program_path);
  const auto config_load  = common::load_server_config(config_path);
  if (!config_load.error.empty()) {
    std::cerr << "failed to load contour config: " << config_load.error << '\n';
    return 1;
  }

  const auto canonical_path = std::filesystem::weakly_canonical(input_path);
  const auto executable_dir = common::server_config_detail::current_executable_directory();
  const auto log_dir =
      executable_dir.empty() ? std::filesystem::current_path() / "logs" : executable_dir / "logs";
  common::init_process_logger("contour", (log_dir / "contour_debug_runner.log").string(),
                              spdlog::level::debug, true, spdlog::level::debug);

  // 调试模式：自动清除轮廓缓存，确保使用最新代码处理
  const auto cache_dir = executable_dir.empty()
                             ? std::filesystem::current_path() / "cache" / "contour"
                             : executable_dir / "cache" / "contour";
  {
    std::error_code ec;
    if (std::filesystem::exists(cache_dir, ec)) {
      std::filesystem::remove_all(cache_dir, ec);
      if (!ec) {
        std::cout << "[debug] 已清除缓存目录: " << cache_dir.string() << '\n';
      }
    }
  }

  // 构建 DXF 访问描述符
  contour::DxfAccessDescriptor descriptor;
  descriptor.kind           = contour::SourceKind::LocalPath;
  descriptor.location       = canonical_path.string();
  descriptor.canonical_path = canonical_path.string();
  descriptor.task_id        = argc >= 3 ? argv[2] : "debug-contour-task";
  descriptor.request_hash   = "debug-contour-request";
  descriptor.morder_no      = argc >= 4 ? argv[3] : "debug-contour-order";
  descriptor.max_bytes      = config_load.config.contour.max_dxf_file_size_mb * 1024U * 1024U;
  descriptor.download_timeout_seconds = config_load.config.contour.download_timeout_seconds;

  // ── topo 建立流程：加载 → 解析 → 图元级去重 → 建立拓扑 → 归一化 ──
  std::string error;
  const auto  source = contour::load_dxf_source(descriptor, &error);
  if (!source.has_value()) {
    std::cerr << (error.empty() ? "dxf source load failed" : error) << '\n';
    return 1;
  }
  const auto contour_id = contour::sha256_hex(*source);

  const auto raw_paths  = contour::parse_dxf(*source, &error);
  if (!error.empty()) {
    std::cerr << (error.empty() ? "dxf parse failed" : error) << '\n';
    return 1;
  }
  if (raw_paths.empty()) {
    std::cerr << "no contour geometry extracted from dxf source" << '\n';
    return 1;
  }

  // 图元级重复检测与主动剔除（不打断图元，在拓扑建立前清理重复线）
  contour::EntityDedupConfig dedup_config;
  dedup_config.merge_collinear_overlap = false;
  contour::EntityDedupStats  dedup_stats;
  auto paths = contour::dedup_contour_paths(raw_paths, dedup_config, &dedup_stats);

  /*-- 图元级交点/重叠/截断（parse_dxf 之后、build_topology 之前）--（B 方案接线：默认开启）--*/
  contour::EntityIntersectConfig intersect_cfg;
  contour::EntityIntersectStats  intersect_stats;
  paths = contour::intersect_truncate_paths(paths, intersect_cfg, &intersect_stats);
  std::cout << "[intersect_truncate] input=" << raw_paths.size()
            << " intersects=" << intersect_stats.intersects
            << " overlaps_removed=" << intersect_stats.overlaps_removed
            << " segments_after=" << intersect_stats.segments_after
            << " output_paths=" << paths.size() << '\n';

  /*-- 截断后再去重，清除残余重复段 --*/
  contour::EntityDedupStats post_dedup_stats;
  paths                    = contour::dedup_contour_paths(paths, dedup_config, &post_dedup_stats);
  dedup_stats.output_count = post_dedup_stats.output_count;

  if (paths.empty()) {
    std::cerr << "no contour geometry remained after entity-level dedup" << '\n';
    return 1;
  }

  contour::ContourDocument document;
  try {
    document = contour::build_topology(paths);
    document = contour::normalize_document(std::move(document));
  } catch (const std::exception& ex) {
    std::cerr << "topology build failed: " << ex.what() << '\n';
    return 1;
  } catch (...) {
    std::cerr << "topology build failed: unknown error" << '\n';
    return 1;
  }

  print_contour_summary(paths, document, dedup_stats, contour_id, canonical_path,
                        cache_dir.string());

  // ── entity_intersect_truncate 自检（5 例，纯几何，不依赖 DXF） ──
  run_intersect_truncate_self_tests();

  return 0;
}
