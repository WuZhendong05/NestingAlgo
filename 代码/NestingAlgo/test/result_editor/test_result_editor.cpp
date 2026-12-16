// result_editor fallback executable
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <sstream>
#include <string>

namespace {

int fail(const char *message) {
	std::cerr << message << '\n';
	return EXIT_FAILURE;
}

std::string read_text(const std::filesystem::path &path) {
	std::ifstream input(path, std::ios::binary);
	std::ostringstream buffer;
	buffer << input.rdbuf();
	return buffer.str();
}

bool contains_all(const std::string &text, std::initializer_list<const char *> needles) {
	for (const auto *needle : needles) {
		if (text.find(needle) == std::string::npos) {
			return false;
		}
	}
	return true;
}

}  // namespace

int main() {
	const auto source_root = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
	const auto html = read_text(source_root / "src" / "result_editor" / "index.html");
	const auto state_js = read_text(source_root / "src" / "result_editor" / "editor_state.js");
	const auto renderer_js = read_text(source_root / "src" / "result_editor" / "canvas_renderer.js");
	const auto interactions_js = read_text(source_root / "src" / "result_editor" / "interaction_controller.js");
	const auto export_js = read_text(source_root / "src" / "result_editor" / "export_serializer.js");

	if (html.empty() || state_js.empty() || renderer_js.empty() || interactions_js.empty() || export_js.empty()) {
		return fail("result_editor assets missing");
	}
	if (!contains_all(html, {"editorCanvas", "editor_state.js", "canvas_renderer.js", "interaction_controller.js", "export_serializer.js"})) {
		return fail("result_editor html wiring failed");
	}
	if (!contains_all(state_js, {"loadResult", "movePart", "rotatePart", "deletePart", "undo"})) {
		return fail("result_editor state api missing");
	}
	if (!contains_all(renderer_js, {"render", "fillRect", "fillText"})) {
		return fail("result_editor renderer api missing");
	}
	if (!contains_all(interactions_js, {"setupInteractions", "mousedown", "keydown"})) {
		return fail("result_editor interaction api missing");
	}
	if (!contains_all(export_js, {"exportResult", "importResult"})) {
		return fail("result_editor export api missing");
	}

	return EXIT_SUCCESS;
}
