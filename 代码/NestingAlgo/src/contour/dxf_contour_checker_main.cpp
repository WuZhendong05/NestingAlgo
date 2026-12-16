#include "dxf_parser_adapter.h"
#include "entity_dedup.h"
#include "entity_gap_close.h"
#include "entity_intersect_truncate.h"
#include "contour_model.h"
#include "contour_normalizer.h"
#include "topology_builder.h"

#include "../common/core/server_config.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace {

namespace fs = std::filesystem;

enum class ResultKind {
    Pass,
    MultiSheet,
    MultiLayer,
    OuterZero,
    OuterMulti,
    ParseError,
    TopologyError,
    ReadError
};

struct FileResult {
    std::string file_name;
    std::string full_path;
    ResultKind kind = ResultKind::Pass;
    std::string detail;
    std::size_t outer_count = 0;
};

fs::path path_from_utf8(const std::string &text) {
#ifdef _WIN32
#if defined(__cpp_lib_char8_t)
    return fs::path(reinterpret_cast<const char8_t *>(text.c_str()));
#else
    return fs::u8path(text);
#endif
#else
    return fs::path(text);
#endif
}

std::string path_to_utf8(const fs::path &path) {
#ifdef _WIN32
    const auto u8 = path.u8string();
#if defined(__cpp_lib_char8_t)
    return std::string(reinterpret_cast<const char *>(u8.c_str()), u8.size());
#else
    return std::string(u8.begin(), u8.end());
#endif
#else
    return path.string();
#endif
}

#ifdef _WIN32
std::string utf8_from_wide(const std::wstring &text) {
    if (text.empty()) {
        return {};
    }

    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                         static_cast<int>(text.size()), nullptr,
                                         0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }

    std::string converted(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                        static_cast<int>(text.size()), converted.data(), size,
                        nullptr, nullptr);
    return converted;
}
#endif

/*-- MSVC main() 的 argv 是 ANSI(ACP) 编码，中文路径会变成非法 UTF-8；
      改从宽字符命令行取参数并统一转成 UTF-8 --*/
std::vector<std::string> process_arguments_utf8(int argc, char *argv[]) {
#ifdef _WIN32
    int wide_argc = 0;
    LPWSTR *wide_argv = CommandLineToArgvW(GetCommandLineW(), &wide_argc);
    if (wide_argv != nullptr && wide_argc > 0) {
        std::vector<std::string> args;
        args.reserve(static_cast<std::size_t>(wide_argc));
        for (int index = 0; index < wide_argc; ++index) {
            args.push_back(utf8_from_wide(wide_argv[index]));
        }
        LocalFree(wide_argv);
        return args;
    }
#endif
    if (argv == nullptr || argc <= 0) {
        return {};
    }
    return std::vector<std::string>(argv, argv + argc);
}

#ifdef _WIN32
/*-- 控制台代码页是进程间共享状态：临时切到 UTF-8 便于中文路径正常显示，
      退出时恢复原值，避免影响同窗口后续命令 --*/
class Console_output_utf8_scope {
public:
    Console_output_utf8_scope() {
        original_code_page_ = GetConsoleOutputCP();
        if (original_code_page_ != 0 && original_code_page_ != CP_UTF8) {
            SetConsoleOutputCP(CP_UTF8);
        }
    }

    ~Console_output_utf8_scope() {
        if (original_code_page_ != 0 && original_code_page_ != CP_UTF8) {
            SetConsoleOutputCP(original_code_page_);
        }
    }

    Console_output_utf8_scope(const Console_output_utf8_scope &) = delete;
    Console_output_utf8_scope &operator=(const Console_output_utf8_scope &) = delete;

private:
    UINT original_code_page_ = 0;
};
#endif

std::string read_text_file(const fs::path &path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return {};
    }
    std::ostringstream ss;
    ss << input.rdbuf();
    return ss.str();
}

std::string trim_copy(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() &&
           std::isspace(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

std::string to_lower_ascii(std::string text) {
    for (char &ch : text) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return text;
}

bool equals_ignore_case(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) {
            return false;
        }
    }
    return true;
}

bool is_dxf_extension(const fs::path &path) {
    const auto ext = to_lower_ascii(path_to_utf8(path.extension()));
    return ext == ".dxf";
}

std::vector<fs::path> collect_dxf_files(const fs::path &dir) {
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_regular_file(ec) || ec) {
            continue;
        }
        if (is_dxf_extension(entry.path())) {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

/*-- 轻量 DXF group 对扫描：严格按成对行读取，保留空 value（如空图层名） --*/
bool next_dxf_pair(const std::string &source,
                   std::size_t &pos,
                   int &code,
                   std::string &value) {
    auto read_line = [&](std::string &out) -> bool {
        if (pos >= source.size()) {
            return false;
        }
        const std::size_t start = pos;
        while (pos < source.size() && source[pos] != '\n' && source[pos] != '\r') {
            ++pos;
        }
        out.assign(source, start, pos - start);
        if (pos < source.size() && source[pos] == '\r') {
            ++pos;
        }
        if (pos < source.size() && source[pos] == '\n') {
            ++pos;
        }
        return true;
    };

    std::string code_line;
    std::string value_line;
    if (!read_line(code_line) || !read_line(value_line)) {
        return false;
    }
    code_line = trim_copy(code_line);
    value_line = trim_copy(value_line);
    try {
        code = std::stoi(code_line);
    } catch (...) {
        code = -1;
    }
    value = std::move(value_line);
    return true;
}

struct PrecheckInfo {
    bool multi_sheet = false;
    bool multi_layer = false;
    std::vector<std::string> paper_layouts;
    std::vector<std::string> entity_layers;
};

/*-- 前置：LAYOUT 中 paper layout>1；ENTITIES 段 group8 图层去重>1 --*/
PrecheckInfo analyze_precheck(const std::string &source) {
    PrecheckInfo info;
    std::set<std::string> layers;
    std::set<std::string> paper_layouts;

    enum class Section {
        None,
        Entities,
        Objects,
        Other
    };
    Section section = Section::None;
    bool in_layout = false;
    std::string layout_name;

    auto commit_layout_if_needed = [&]() {
        if (in_layout && !layout_name.empty() && !equals_ignore_case(layout_name, "Model")) {
            paper_layouts.insert(layout_name);
        }
        in_layout = false;
        layout_name.clear();
    };

    std::size_t pos = 0;
    int code = 0;
    std::string value;
    while (next_dxf_pair(source, pos, code, value)) {
        if (code == 0 && equals_ignore_case(value, "SECTION")) {
            int next_code = 0;
            std::string next_value;
            if (!next_dxf_pair(source, pos, next_code, next_value)) {
                break;
            }
            if (next_code == 2) {
                if (equals_ignore_case(next_value, "ENTITIES")) {
                    section = Section::Entities;
                } else if (equals_ignore_case(next_value, "OBJECTS")) {
                    section = Section::Objects;
                } else {
                    section = Section::Other;
                }
            }
            continue;
        }
        if (code == 0 && equals_ignore_case(value, "ENDSEC")) {
            commit_layout_if_needed();
            section = Section::None;
            continue;
        }

        if (section == Section::Objects) {
            if (code == 0) {
                commit_layout_if_needed();
                in_layout = equals_ignore_case(value, "LAYOUT");
                continue;
            }
            if (in_layout && code == 1) {
                /*-- LAYOUT 对象 name 通常在 group 1 --*/
                layout_name = value;
            }
            continue;
        }

        if (section == Section::Entities && code == 8) {
            layers.insert(value.empty() ? "0" : value);
        }
    }

    commit_layout_if_needed();

    info.paper_layouts.assign(paper_layouts.begin(), paper_layouts.end());
    info.entity_layers.assign(layers.begin(), layers.end());
    info.multi_sheet = paper_layouts.size() > 1;
    info.multi_layer = layers.size() > 1;
    return info;
}

std::string join_list(const std::vector<std::string> &items) {
    if (items.empty()) {
        return "(none)";
    }
    std::ostringstream oss;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) {
            oss << ", ";
        }
        oss << items[i];
    }
    return oss.str();
}

const char *kind_label(ResultKind kind) {
    switch (kind) {
    case ResultKind::Pass:
        return "pass";
    case ResultKind::MultiSheet:
        return "multi_sheet";
    case ResultKind::MultiLayer:
        return "multi_layer";
    case ResultKind::OuterZero:
        return "outer_count_zero";
    case ResultKind::OuterMulti:
        return "outer_count_multi";
    case ResultKind::ParseError:
        return "parse_error";
    case ResultKind::TopologyError:
        return "topology_error";
    case ResultKind::ReadError:
        return "error";
    }
    return "error";
}

const char *kind_category(ResultKind kind) {
    switch (kind) {
    case ResultKind::Pass:
        return "pass";
    case ResultKind::MultiSheet:
        return "multi_sheet";
    case ResultKind::MultiLayer:
        return "multi_layer";
    case ResultKind::OuterZero:
        return "outer_count_zero";
    case ResultKind::OuterMulti:
        return "outer_count_multi";
    case ResultKind::ParseError:
    case ResultKind::TopologyError:
    case ResultKind::ReadError:
        return "error";
    }
    return "error";
}

std::string html_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        switch (ch) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        case '\'':
            out += "&#39;";
            break;
        default:
            out.push_back(ch);
            break;
        }
    }
    return out;
}

std::string now_local_string() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm_buf {};
#ifdef _WIN32
    localtime_s(&tm_buf, &t);
#else
    localtime_r(&t, &tm_buf);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm_buf, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

FileResult check_one_file(const fs::path &path) {
    FileResult result;
    result.file_name = path_to_utf8(path.filename());
    result.full_path = path_to_utf8(fs::absolute(path));

    const auto source = read_text_file(path);
    if (source.empty()) {
        result.kind = ResultKind::ReadError;
        result.detail = "failed to read file or file is empty";
        return result;
    }

    /*-- 诊断信息：不作为硬失败前置条件（对齐 bench outer_contours==1） --*/
    const auto precheck = analyze_precheck(source);
    const std::string diag = "layers=" + join_list(precheck.entity_layers) +
                             "; paper_layouts=" + join_list(precheck.paper_layouts);

    /*-- 对齐 preprocess_test / contour_worker 预处理顺序 --*/
    std::string parse_error;
    auto paths = contour::parse_dxf(source, &parse_error);
    if (!parse_error.empty()) {
        result.kind = ResultKind::ParseError;
        result.detail = parse_error + "; " + diag;
        return result;
    }

    paths = contour::close_gaps_in_paths(paths);
    paths = contour::dedup_contour_paths(paths);
    paths = contour::intersect_truncate_paths(paths);
    paths = contour::dedup_contour_paths(paths);

    contour::ContourDocument document;
    try {
        document = contour::build_topology(paths);
    } catch (const std::exception &ex) {
        result.kind = ResultKind::TopologyError;
        result.detail = std::string(ex.what()) + "; " + diag;
        return result;
    } catch (...) {
        result.kind = ResultKind::TopologyError;
        result.detail = "unknown topology error; " + diag;
        return result;
    }
    document = contour::normalize_document(std::move(document));

    result.outer_count = document.outer_contours.size();
    if (result.outer_count == 1) {
        result.kind = ResultKind::Pass;
        result.detail = "outer_contours=1; " + diag;
        return result;
    }
    if (result.outer_count == 0) {
        result.kind = ResultKind::OuterZero;
        result.detail = "outer_contours=0; " + diag;
        return result;
    }
    result.kind = ResultKind::OuterMulti;
    result.detail = "outer_contours=" + std::to_string(result.outer_count) + "; " + diag;
    return result;
}

bool write_html_report(const fs::path &report_path,
                       const fs::path &scan_dir,
                       const std::vector<FileResult> &results) {
    std::size_t pass_count = 0;
    std::size_t outer_fail_count = 0;
    std::size_t error_count = 0;
    for (const auto &item : results) {
        switch (item.kind) {
        case ResultKind::Pass:
            ++pass_count;
            break;
        case ResultKind::OuterZero:
        case ResultKind::OuterMulti:
            ++outer_fail_count;
            break;
        default:
            /*-- parse_error / topology_error / error（含遗留 multi_* 枚举） --*/
            ++error_count;
            break;
        }
    }

    std::ostringstream html;
    html << "<!DOCTYPE html>\n<html lang=\"zh-CN\">\n<head>\n"
         << "<meta charset=\"utf-8\">\n"
         << "<title>DXF Contour Check Report</title>\n"
         << "<style>\n"
         << "body{font-family:Segoe UI,Arial,sans-serif;margin:24px;color:#222;}\n"
         << "h1{margin-bottom:4px;} .meta{color:#555;margin-bottom:16px;}\n"
         << "table{border-collapse:collapse;width:100%;margin-top:12px;}\n"
         << "th,td{border:1px solid #ccc;padding:8px;text-align:left;vertical-align:top;}\n"
         << "th{background:#f5f5f5;} .pass{color:#0a7a2f;} .fail{color:#b00020;}\n"
         << "summary{cursor:pointer;margin-top:16px;font-weight:600;}\n"
         << "</style>\n</head>\n<body>\n"
         << "<h1>DXF Contour Check Report</h1>\n"
         << "<div class=\"meta\">生成时间: " << html_escape(now_local_string())
         << "<br>扫描目录: " << html_escape(path_to_utf8(fs::absolute(scan_dir)))
         << "</div>\n"
         << "<h2>汇总</h2>\n<ul>\n"
         << "<li>测试图纸数量: " << results.size() << "</li>\n"
         << "<li>通过数量: " << pass_count << "</li>\n"
         << "<li>轮廓失败数量: " << outer_fail_count << "</li>\n"
         << "<li>错误数量: " << error_count << "</li>\n"
         << "</ul>\n";

    html << "<h2>不通过明细</h2>\n"
         << "<table>\n<thead><tr>"
         << "<th>文件名</th><th>完整路径</th><th>分类</th><th>详情</th>"
         << "</tr></thead>\n<tbody>\n";
    bool any_fail = false;
    for (const auto &item : results) {
        if (item.kind == ResultKind::Pass) {
            continue;
        }
        any_fail = true;
        html << "<tr class=\"fail\"><td>" << html_escape(item.file_name)
             << "</td><td>" << html_escape(item.full_path)
             << "</td><td>" << html_escape(kind_category(item.kind))
             << "</td><td>" << html_escape(item.detail)
             << "</td></tr>\n";
    }
    if (!any_fail) {
        html << "<tr><td colspan=\"4\">无</td></tr>\n";
    }
    html << "</tbody></table>\n";

    html << "<details open>\n<summary>通过明细（" << pass_count << "）</summary>\n"
         << "<table>\n<thead><tr><th>文件名</th><th>完整路径</th></tr></thead>\n<tbody>\n";
    if (pass_count == 0) {
        html << "<tr><td colspan=\"2\">无</td></tr>\n";
    } else {
        for (const auto &item : results) {
            if (item.kind != ResultKind::Pass) {
                continue;
            }
            html << "<tr class=\"pass\"><td>" << html_escape(item.file_name)
                 << "</td><td>" << html_escape(item.full_path) << "</td></tr>\n";
        }
    }
    html << "</tbody></table>\n</details>\n</body>\n</html>\n";

    std::ofstream out(report_path, std::ios::binary);
    if (!out) {
        return false;
    }
    out << html.str();
    return static_cast<bool>(out);
}

int run_checker(const std::vector<std::string> &args) {
    fs::path input_path;
    if (args.size() >= 2) {
        input_path = path_from_utf8(args[1]);
    } else {
        input_path = common::server_config_detail::current_executable_directory();
        if (input_path.empty()) {
            std::cerr << "Fatal: cannot resolve executable directory\n";
            return 2;
        }
    }

    std::error_code ec;
    if (!fs::exists(input_path, ec) || ec) {
        std::cerr << "Fatal: input path does not exist or cannot be accessed: "
                  << path_to_utf8(input_path) << '\n';
        return 2;
    }

    fs::path scan_dir;
    std::vector<fs::path> files;
    if (fs::is_directory(input_path, ec) && !ec) {
        scan_dir = input_path;
        files = collect_dxf_files(scan_dir);
    } else if (fs::is_regular_file(input_path, ec) && !ec &&
               is_dxf_extension(input_path)) {
        scan_dir = input_path.parent_path();
        if (scan_dir.empty()) {
            scan_dir = ".";
        }
        files.push_back(input_path);
    } else {
        std::cerr << "Fatal: input path must be a directory or a .dxf file: "
                  << path_to_utf8(input_path) << '\n';
        return 2;
    }

    std::cout << "Scan directory: " << path_to_utf8(fs::absolute(scan_dir)) << '\n';
    std::cout << "DXF files found: " << files.size() << '\n';

    std::vector<FileResult> results;
    results.reserve(files.size());
    std::size_t pass_count = 0;
    for (const auto &file : files) {
        FileResult item;
        try {
            item = check_one_file(file);
        } catch (const std::exception &ex) {
            item.file_name = path_to_utf8(file.filename());
            item.full_path = path_to_utf8(fs::absolute(file));
            item.kind = ResultKind::ReadError;
            item.detail = ex.what();
        } catch (...) {
            item.file_name = path_to_utf8(file.filename());
            item.full_path = path_to_utf8(fs::absolute(file));
            item.kind = ResultKind::ReadError;
            item.detail = "unknown error";
        }
        if (item.kind == ResultKind::Pass) {
            ++pass_count;
        }
        std::cout << "[" << kind_label(item.kind) << "] "
                  << item.file_name << " :: " << item.detail << '\n';
        results.push_back(std::move(item));
    }

    const auto report_path = scan_dir / "dxf_contour_check_report.html";
    if (!write_html_report(report_path, scan_dir, results)) {
        std::cerr << "Fatal: failed to write HTML report: "
                  << path_to_utf8(report_path) << '\n';
        return 2;
    }

    const auto abs_report = fs::absolute(report_path);
    std::cout << "\nSummary:\n"
              << "  total: " << results.size() << '\n'
              << "  pass:  " << pass_count << '\n'
              << "  fail:  " << (results.size() - pass_count) << '\n'
              << "HTML report: " << path_to_utf8(abs_report) << '\n';

    if (results.empty()) {
        /*-- 无 DXF 也视为完成（报告已写）；非致命 --*/
        return 0;
    }
    return (pass_count == results.size()) ? 0 : 1;
}

}  // namespace

int main(int argc, char *argv[]) {
#ifdef _WIN32
    Console_output_utf8_scope console_utf8;
#endif
    try {
        return run_checker(process_arguments_utf8(argc, argv));
    } catch (const std::exception &ex) {
        std::cerr << "Fatal: " << ex.what() << '\n';
    } catch (...) {
        std::cerr << "Fatal: unknown error\n";
    }
    return 2;
}
