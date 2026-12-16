#include "../../src/contour/compact_contour_serializer.h"
#include "../../src/contour/contour_cache_store.h"
#include "../../src/contour/contour_normalizer.h"
#include "../../src/contour/dxf_parser_adapter.h"
#include "../../src/contour/dxf_source_loader.h"
#include "../../src/contour/crypto_hash.h"
#include "../../src/contour/contour_model.h"
#include "../../src/contour/topology_builder.h"
#include "../../src/3rd/httplib.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace contour;

namespace {

int fail(const char *message) {
    std::cerr << message << '\n';
    return EXIT_FAILURE;
}

std::string utf8_string_from_path(const std::filesystem::path &path) {
    const auto utf8 = path.u8string();
    std::string result;
    result.reserve(utf8.size());
    for (const auto ch : utf8) {
        result.push_back(static_cast<char>(ch));
    }
    return result;
}

std::optional<std::filesystem::path> find_dxf_by_ascii_prefix(const std::string &prefix) {
    std::vector<std::filesystem::path> roots;
    try {
        const auto tempDxfRoot = std::filesystem::temp_directory_path() / "NestingAlgo" / "dxf";
        if (std::filesystem::exists(tempDxfRoot)) {
            roots.push_back(tempDxfRoot);
        }
    } catch (...) {}
    roots.push_back(std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() / "dxf");

    for (const auto &dxfRoot : roots) {
        if (!std::filesystem::exists(dxfRoot)) {
            continue;
        }
        for (const auto &entry : std::filesystem::directory_iterator(dxfRoot)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            const auto filename = entry.path().filename().string();
            if (filename.rfind(prefix, 0) == 0 && entry.path().extension() == ".dxf") {
                return entry.path();
            }
        }
    }
    return std::nullopt;
}

double signed_area(const std::vector<Point> &points) {
    if (points.size() < 3) {
        return 0.0;
    }
    double area = 0.0;
    for (std::size_t i = 0; i + 1 < points.size(); ++i) {
        area += points[i].x * points[i + 1].y - points[i + 1].x * points[i].y;
    }
    return area / 2.0;
}

struct LoopDef {
    std::string layer;
    std::vector<Point> vertices;
};

std::string build_dxf(const std::vector<LoopDef> &loops) {
    std::ostringstream out;
    out << "0\nSECTION\n2\nENTITIES\n";
    for (const auto &loop : loops) {
        out << "0\nLWPOLYLINE\n8\n" << loop.layer << "\n70\n1\n";
        for (const auto &point : loop.vertices) {
            out << "10\n" << point.x << "\n20\n" << point.y << "\n";
        }
    }
    out << "0\nENDSEC\n0\nEOF\n";
    return out.str();
}

std::string build_model_space_filter_dxf() {
    return
        "0\nSECTION\n2\nTABLES\n"
        "0\nTABLE\n2\nBLOCK_RECORD\n"
        "0\nBLOCK_RECORD\n5\n10\n2\n*Model_Space\n"
        "0\nBLOCK_RECORD\n5\n20\n2\n*Paper_Space\n"
        "0\nENDTAB\n0\nENDSEC\n"
        "0\nSECTION\n2\nBLOCKS\n"
        "0\nLWPOLYLINE\n8\nBLOCK\n70\n1\n10\n100\n20\n100\n10\n110\n20\n100\n10\n110\n20\n110\n10\n100\n20\n110\n"
        "0\nENDSEC\n"
        "0\nSECTION\n2\nENTITIES\n"
        "0\nLWPOLYLINE\n330\n10\n8\nMODEL\n70\n1\n10\n0\n20\n0\n10\n10\n20\n0\n10\n10\n20\n10\n10\n0\n20\n10\n"
        "0\nLWPOLYLINE\n330\n20\n8\nLAYOUT\n70\n1\n10\n20\n20\n20\n10\n30\n20\n20\n10\n30\n20\n30\n10\n20\n20\n30\n"
        "0\nENDSEC\n0\nEOF\n";
}

std::string build_curve_dxf() {
    std::ostringstream out;
    out << "0\nSECTION\n2\nENTITIES\n";
    out << "0\nCIRCLE\n8\nCUT-CIRCLE\n10\n20\n20\n20\n40\n10\n";
    out << "0\nARC\n8\nCUT-ARC\n10\n100\n20\n100\n40\n12\n50\n0\n51\n90\n";
    out << "0\nARC\n8\nCUT-ARC\n10\n100\n20\n100\n40\n12\n50\n90\n51\n180\n";
    out << "0\nARC\n8\nCUT-ARC\n10\n100\n20\n100\n40\n12\n50\n180\n51\n270\n";
    out << "0\nARC\n8\nCUT-ARC\n10\n100\n20\n100\n40\n12\n50\n270\n51\n360\n";
    out << "0\nENDSEC\n0\nEOF\n";
    return out.str();
}

std::string build_negative_ocs_curve_dxf() {
    return
        "0\nSECTION\n2\nENTITIES\n"
        "0\nLINE\n8\nCUT\n10\n10\n20\n0\n30\n-5\n11\n0\n21\n0\n31\n-5\n"
        "0\nARC\n8\nCUT\n10\n-5\n20\n0\n30\n5\n40\n5\n50\n0\n51\n180\n210\n0\n220\n0\n230\n-1\n"
        "0\nCIRCLE\n8\nCUT\n10\n-20\n20\n0\n30\n5\n40\n2\n210\n0\n220\n0\n230\n-1\n"
        "0\nPOLYLINE\n8\nCUT\n66\n1\n70\n0\n"
        "0\nVERTEX\n8\nCUT\n10\n0\n20\n0\n"
        "0\nVERTEX\n8\nCUT\n10\n10\n20\n0\n"
        "0\nSEQEND\n8\nCUT\n"
        "0\nENDSEC\n0\nEOF\n";
}

std::string build_bulge_dxf() {
    std::ostringstream out;
    out << "0\nSECTION\n2\nENTITIES\n";
    out << "0\nLWPOLYLINE\n8\nCUT-BULGE\n70\n1\n";
    out << "10\n20\n20\n0\n42\n0.41421356237\n";
    out << "10\n40\n20\n20\n42\n0\n";
    out << "10\n20\n20\n40\n42\n0.41421356237\n";
    out << "10\n0\n20\n20\n42\n0\n";
    out << "0\nENDSEC\n0\nEOF\n";
    return out.str();
}

std::string build_spline_dxf() {
    std::ostringstream out;
    out << "0\nSECTION\n2\nENTITIES\n";
    out << "0\nSPLINE\n8\nCUT-SPLINE\n70\n1\n71\n3\n";
    out << "10\n0\n20\n0\n";
    out << "10\n30\n20\n0\n";
    out << "10\n40\n20\n20\n";
    out << "10\n20\n20\n40\n";
    out << "10\n0\n20\n30\n";
    out << "10\n-10\n20\n10\n";
    out << "0\nENDSEC\n0\nEOF\n";
    return out.str();
}

std::string build_ellipse_dxf() {
    std::ostringstream out;
    out << "0\nSECTION\n2\nENTITIES\n";
    out << "0\nELLIPSE\n8\nCUT-ELLIPSE\n10\n20\n20\n15\n30\n0\n";
    out << "11\n10\n21\n0\n31\n0\n210\n0\n220\n0\n230\n1\n";
    out << "40\n0.5\n41\n0\n42\n6.283185307179586\n";
    out << "0\nENDSEC\n0\nEOF\n";
    return out.str();
}

bool contains_primitive_type(const std::vector<ParsedContourPath> &paths, const std::string &type) {
    for (const auto &path : paths) {
        for (const auto &primitive : path.primitives) {
            if (primitive.is_array() && !primitive.empty() && primitive[0].is_string() && primitive[0].get<std::string>() == type) {
                return true;
            }
        }
    }
    return false;
}

std::string percent_encode_url_bytes(std::string_view text) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(text.size() * 3);
    for (const unsigned char ch : text) {
        const bool safe =
            (ch >= '0' && ch <= '9') ||
            (ch >= 'A' && ch <= 'Z') ||
            (ch >= 'a' && ch <= 'z') ||
            ch == '-' || ch == '.' || ch == '_' || ch == '~' ||
            ch == '/' || ch == ':';
        if (safe) {
            encoded.push_back(static_cast<char>(ch));
            continue;
        }
        encoded.push_back('%');
        encoded.push_back(kHex[(ch >> 4) & 0x0F]);
        encoded.push_back(kHex[ch & 0x0F]);
    }
    return encoded;
}

std::string path_to_file_url(const std::filesystem::path &path) {
    const auto generic_u8 = path.generic_u8string();
    const std::string generic_utf8(generic_u8.begin(), generic_u8.end());
#ifdef _WIN32
    return "file:///" + percent_encode_url_bytes(generic_utf8);
#else
    return "file://" + percent_encode_url_bytes(generic_utf8);
#endif
}

bool write_temp_dxf(const std::filesystem::path &path, const std::string &dxf) {
    std::filesystem::remove(path);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        return false;
    }
    output << dxf;
    return static_cast<bool>(output);
}

bool write_temp_https_bundle(const std::filesystem::path &cert_path, const std::filesystem::path &key_path) {
#ifdef _WIN32
    const auto suffix = std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto cs_path = std::filesystem::temp_directory_path() / ("contour_https_cert_" + suffix + ".cs");
    std::ofstream source(cs_path, std::ios::binary | std::ios::trunc);
    if (!source) {
        return false;
    }

    source <<
R"(using System;
using System.Collections.Generic;
using System.IO;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;

public static class CertUtil
{
    private static byte[] EncodeLength(int length)
    {
        if (length < 0x80)
        {
            return new[] { (byte)length };
        }

        var bytes = new List<byte>();
        while (length > 0)
        {
            bytes.Insert(0, (byte)(length & 0xFF));
            length >>= 8;
        }

        bytes.Insert(0, (byte)(0x80 | bytes.Count));
        return bytes.ToArray();
    }

    private static byte[] NormalizeInteger(byte[] value)
    {
        if (value == null || value.Length == 0)
        {
            return new byte[] { 0 };
        }

        var offset = 0;
        while (offset < value.Length - 1 && value[offset] == 0)
        {
            ++offset;
        }

        var trimmed = new byte[value.Length - offset];
        Array.Copy(value, offset, trimmed, 0, trimmed.Length);
        if (trimmed.Length == 0)
        {
            return new byte[] { 0 };
        }

        if ((trimmed[0] & 0x80) != 0)
        {
            var prefixed = new byte[trimmed.Length + 1];
            prefixed[0] = 0;
            Array.Copy(trimmed, 0, prefixed, 1, trimmed.Length);
            return prefixed;
        }

        return trimmed;
    }

    private static byte[] EncodeInteger(byte[] value)
    {
        var normalized = NormalizeInteger(value);
        using (var ms = new MemoryStream())
        {
            ms.WriteByte(0x02);
            var len = EncodeLength(normalized.Length);
            ms.Write(len, 0, len.Length);
            ms.Write(normalized, 0, normalized.Length);
            return ms.ToArray();
        }
    }

    private static byte[] EncodeSequence(params byte[][] elements)
    {
        var total = 0;
        foreach (var element in elements)
        {
            total += element.Length;
        }

        using (var ms = new MemoryStream())
        {
            ms.WriteByte(0x30);
            var len = EncodeLength(total);
            ms.Write(len, 0, len.Length);
            foreach (var element in elements)
            {
                ms.Write(element, 0, element.Length);
            }
            return ms.ToArray();
        }
    }

    private static byte[] EncodeRsaPrivateKey(RSAParameters p)
    {
        return EncodeSequence(
            EncodeInteger(new byte[] { 0 }),
            EncodeInteger(p.Modulus),
            EncodeInteger(p.Exponent),
            EncodeInteger(p.D),
            EncodeInteger(p.P),
            EncodeInteger(p.Q),
            EncodeInteger(p.DP),
            EncodeInteger(p.DQ),
            EncodeInteger(p.InverseQ));
    }

    private static string ToPem(string label, byte[] der)
    {
        var base64 = Convert.ToBase64String(der, Base64FormattingOptions.InsertLineBreaks);
        return "-----BEGIN " + label + "-----\n" + base64 + "\n-----END " + label + "-----\n";
    }

    public static void WritePemFiles(string certPath, string keyPath)
    {
        using (var rsa = RSA.Create(2048))
        {
            var req = new CertificateRequest("CN=localhost", rsa, HashAlgorithmName.SHA256, RSASignaturePadding.Pkcs1);
            var san = new SubjectAlternativeNameBuilder();
            san.AddDnsName("localhost");
            req.CertificateExtensions.Add(san.Build());
            using (var cert = req.CreateSelfSigned(DateTimeOffset.UtcNow.AddDays(-1), DateTimeOffset.UtcNow.AddDays(1)))
            {
                var certBytes = cert.Export(X509ContentType.Cert);
                var keyBytes = EncodeRsaPrivateKey(rsa.ExportParameters(true));
                File.WriteAllText(certPath, ToPem("CERTIFICATE", certBytes), Encoding.ASCII);
                File.WriteAllText(keyPath, ToPem("RSA PRIVATE KEY", keyBytes), Encoding.ASCII);
            }
        }
    }
}
)";
    source.close();

    std::ostringstream command;
    command
        << "powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \""
        << "Add-Type -Path '" << cs_path.string() << "'; "
        << "[CertUtil]::WritePemFiles('" << cert_path.string() << "', '" << key_path.string() << "');\"";
    const auto ok = std::system(command.str().c_str()) == 0;
    std::error_code ec;
    std::filesystem::remove(cs_path, ec);
    return ok;
#else
    auto shell_quote = [](const std::string &value) {
        std::string quoted;
        quoted.reserve(value.size() + 2);
        quoted.push_back('\'');
        for (const auto ch : value) {
            if (ch == '\'') {
                quoted += "'\\''";
                continue;
            }
            quoted.push_back(ch);
        }
        quoted.push_back('\'');
        return quoted;
    };

    std::ostringstream command;
    command
        << "openssl req -x509 -newkey rsa:2048 -keyout " << shell_quote(key_path.string())
        << " -out " << shell_quote(cert_path.string())
        << " -days 1 -nodes -subj '/CN=localhost' -addext 'subjectAltName=DNS:localhost' >/dev/null 2>&1";
    return std::system(command.str().c_str()) == 0;
#endif
}

std::wstring quote_windows_argument(const std::wstring &value) {
    std::wstring quoted;
    quoted.reserve(value.size() + 2);
    quoted.push_back(L'"');
    for (const auto ch : value) {
        if (ch == L'"') {
            quoted.push_back(L'\\');
        }
        quoted.push_back(ch);
    }
    quoted.push_back(L'"');
    return quoted;
}

std::filesystem::path write_temp_https_server_script() {
    const auto suffix = std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto path = std::filesystem::temp_directory_path() / ("contour_https_server_" + suffix + ".py");
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output <<
        "import http.server\n"
        "import ssl\n"
        "import sys\n"
        "\n"
        "BODY = b\"0\\nSECTION\\n2\\nENTITIES\\n0\\nLWPOLYLINE\\n8\\nCUT\\n10\\n0\\n20\\n0\\n10\\n12\\n20\\n0\\n10\\n12\\n20\\n12\\n10\\n0\\n20\\n12\\n0\\nENDSEC\\n0\\nEOF\\n\"\n"
        "\n"
        "class Handler(http.server.BaseHTTPRequestHandler):\n"
        "    def do_GET(self):\n"
        "        if self.path != '/sample.dxf':\n"
        "            self.send_response(404)\n"
        "            self.end_headers()\n"
        "            return\n"
        "        self.send_response(200)\n"
        "        self.send_header('Content-Type', 'text/plain')\n"
        "        self.send_header('Content-Length', str(len(BODY)))\n"
        "        self.end_headers()\n"
        "        self.wfile.write(BODY)\n"
        "\n"
        "    def log_message(self, format, *args):\n"
        "        pass\n"
        "\n"
        "cert_path = sys.argv[1]\n"
        "key_path = sys.argv[2]\n"
        "server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)\n"
        "context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)\n"
        "context.load_cert_chain(certfile=cert_path, keyfile=key_path)\n"
        "server.socket = context.wrap_socket(server.socket, server_side=True)\n"
        "print(server.server_port, flush=True)\n"
        "server.serve_forever()\n";
    return path;
}

struct RunningPythonServer {
#ifdef _WIN32
    PROCESS_INFORMATION process_info{};
    HANDLE stdout_read = nullptr;
#else
    pid_t pid = -1;
    int stdout_read = -1;
#endif
};

bool start_python_https_server(
    const std::filesystem::path &script_path,
    const std::filesystem::path &cert_path,
    const std::filesystem::path &key_path,
    RunningPythonServer *server,
    int *port) {
#ifdef _WIN32
    SECURITY_ATTRIBUTES security_attributes{};
    security_attributes.nLength = sizeof(security_attributes);
    security_attributes.bInheritHandle = TRUE;

    HANDLE stdout_read = nullptr;
    HANDLE stdout_write = nullptr;
    if (!CreatePipe(&stdout_read, &stdout_write, &security_attributes, 0)) {
        return false;
    }
    SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW startup_info{};
    startup_info.cb = sizeof(startup_info);
    startup_info.dwFlags = STARTF_USESTDHANDLES;
    startup_info.hStdOutput = stdout_write;
    startup_info.hStdError = stdout_write;
    startup_info.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    const std::wstring command =
        L"python -u " + quote_windows_argument(script_path.wstring()) + L" " +
        quote_windows_argument(cert_path.wstring()) + L" " +
        quote_windows_argument(key_path.wstring());
    std::wstring mutable_command = command;

    PROCESS_INFORMATION process_info{};
    const auto created = CreateProcessW(
        nullptr,
        mutable_command.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &startup_info,
        &process_info);

    CloseHandle(stdout_write);
    if (!created) {
        CloseHandle(stdout_read);
        return false;
    }

    std::string port_text;
    char ch = '\0';
    DWORD bytes_read = 0;
    while (ReadFile(stdout_read, &ch, 1, &bytes_read, nullptr) && bytes_read == 1) {
        if (ch == '\n') {
            break;
        }
        if (ch != '\r') {
            port_text.push_back(ch);
        }
    }

    if (port_text.empty()) {
        TerminateProcess(process_info.hProcess, 1);
        WaitForSingleObject(process_info.hProcess, 5000);
        CloseHandle(process_info.hThread);
        CloseHandle(process_info.hProcess);
        CloseHandle(stdout_read);
        return false;
    }

    try {
        *port = std::stoi(port_text);
    } catch (...) {
        TerminateProcess(process_info.hProcess, 1);
        WaitForSingleObject(process_info.hProcess, 5000);
        CloseHandle(process_info.hThread);
        CloseHandle(process_info.hProcess);
        CloseHandle(stdout_read);
        return false;
    }

    server->process_info = process_info;
    server->stdout_read = stdout_read;
    return true;
#else
    int stdout_pipe[2] = {-1, -1};
    if (::pipe(stdout_pipe) != 0) {
        return false;
    }

    const auto script_text = script_path.string();
    const auto cert_text = cert_path.string();
    const auto key_text = key_path.string();
    const auto pid = ::fork();
    if (pid < 0) {
        ::close(stdout_pipe[0]);
        ::close(stdout_pipe[1]);
        return false;
    }

    if (pid == 0) {
        ::dup2(stdout_pipe[1], STDOUT_FILENO);
        ::dup2(stdout_pipe[1], STDERR_FILENO);
        ::close(stdout_pipe[0]);
        ::close(stdout_pipe[1]);
        ::execlp("python3", "python3", "-u", script_text.c_str(), cert_text.c_str(), key_text.c_str(), static_cast<char *>(nullptr));
        ::execlp("python", "python", "-u", script_text.c_str(), cert_text.c_str(), key_text.c_str(), static_cast<char *>(nullptr));
        _exit(127);
    }

    ::close(stdout_pipe[1]);

    std::string port_text;
    char ch = '\0';
    while (::read(stdout_pipe[0], &ch, 1) == 1) {
        if (ch == '\n') {
            break;
        }
        if (ch != '\r') {
            port_text.push_back(ch);
        }
    }

    if (port_text.empty()) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
        ::close(stdout_pipe[0]);
        return false;
    }

    try {
        *port = std::stoi(port_text);
    } catch (...) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
        ::close(stdout_pipe[0]);
        return false;
    }

    server->pid = pid;
    server->stdout_read = stdout_pipe[0];
    return true;
#endif
}

void stop_python_https_server(RunningPythonServer *server) {
    if (server == nullptr) {
        return;
    }
#ifdef _WIN32
    if (server->process_info.hProcess != nullptr) {
        TerminateProcess(server->process_info.hProcess, 0);
        WaitForSingleObject(server->process_info.hProcess, 5000);
        CloseHandle(server->process_info.hThread);
        CloseHandle(server->process_info.hProcess);
        server->process_info = {};
    }
    if (server->stdout_read != nullptr) {
        CloseHandle(server->stdout_read);
        server->stdout_read = nullptr;
    }
#else
    if (server->pid > 0) {
        ::kill(server->pid, SIGKILL);
        ::waitpid(server->pid, nullptr, 0);
        server->pid = -1;
    }
    if (server->stdout_read >= 0) {
        ::close(server->stdout_read);
        server->stdout_read = -1;
    }
#endif
}

}  // namespace

int main() {
    const auto temp = std::filesystem::temp_directory_path() / "contour_test.dxf";
    const auto dxf = build_dxf({
        {"CUT", {{0.0, 0.0}, {10.0, 0.0}, {10.0, 10.0}, {0.0, 10.0}}},
        {"HOLE", {{2.0, 2.0}, {2.0, 4.0}, {4.0, 4.0}, {4.0, 2.0}}},
    });
    if (!write_temp_dxf(temp, dxf)) {
        return fail("failed to write simple dxf");
    }

    std::string error;

    {
        contour::DxfAccessDescriptor denied_descriptor;
        denied_descriptor.kind = SourceKind::Url;
        denied_descriptor.authorized_url = "http://127.0.0.1:65535/sample.dxf";
        denied_descriptor.max_bytes = 1024 * 1024;
        error.clear();
        const auto denied_loaded = load_dxf_source(denied_descriptor, &error);
        if (denied_loaded.has_value() || error.find("whitelist") == std::string::npos) {
            return fail("url whitelist should deny empty configuration");
        }
    }

    DxfAccessDescriptor descriptor;
    descriptor.kind = SourceKind::LocalPath;
    descriptor.location = temp.string();
    descriptor.max_bytes = 1024 * 1024;

    const auto loaded = load_dxf_source(descriptor, &error);
    if (!loaded.has_value() || loaded->find("LWPOLYLINE") == std::string::npos) {
        return fail("load_dxf_source failed");
    }

    error.clear();
    const auto polylines = parse_dxf(*loaded, &error);
    if (!error.empty() || polylines.size() != 2) {
        return fail("parse_dxf failed");
    }

    error.clear();
    const auto model_space_paths = parse_dxf(build_model_space_filter_dxf(), &error);
    if (!error.empty() || model_space_paths.size() != 1) {
        return fail("model space filtering failed");
    }
    const auto model_space_document = normalize_document(build_topology(model_space_paths));
    if (model_space_document.outer_contours.size() != 1) {
        return fail("model space filtering should retain one outer contour");
    }

    {
        std::vector<ParsedContourPath> edges(4);
        edges[0].polyline.vertices = {{0, 0}, {10, 0}};
        edges[1].polyline.vertices = {{10, 0.00156}, {10, 10}};
        edges[2].polyline.vertices = {{10, 10}, {0, 10}};
        edges[3].polyline.vertices = {{0, 10}, {0, 0}};
        const auto recovered = build_topology(edges);
        if (recovered.outer_contours.size() != 1 || !recovered.geometry.contains("endpointJoins") ||
            edges[1].polyline.vertices.front().y != 0.00156) {
            return fail("unique endpoint pair should close the topology copy only");
        }
        edges.push_back({});
        edges.back().polyline.vertices = {{10.0005, 0.0008}, {11, -1}};
        if (build_topology(edges).geometry.contains("endpointJoins")) {
            return fail("ambiguous endpoints must not trigger contour recovery");
        }
        edges.pop_back();
        edges[1].polyline.vertices.front().y = 0.0021;
        if (build_topology(edges).geometry.contains("endpointJoins")) {
            return fail("oversized gaps must not trigger contour recovery");
        }
    }

    auto document = normalize_document(build_topology(polylines));
    if (document.outer_contours.size() != 1 || document.holes.size() != 1) {
        return fail("topology classification failed");
    }
    if (!document.geometry.is_object() || !document.geometry.contains("r") || document.geometry["r"].size() != 2) {
        return fail("semantic geometry should be preserved for simple dxf");
    }

    const auto curve_temp = std::filesystem::temp_directory_path() / "contour_test_curves.dxf";
    if (!write_temp_dxf(curve_temp, build_curve_dxf())) {
        return fail("failed to write curve dxf");
    }

    descriptor.location = curve_temp.string();
    error.clear();
    const auto curve_loaded = load_dxf_source(descriptor, &error);
    if (!curve_loaded.has_value() || curve_loaded->find("CIRCLE") == std::string::npos || curve_loaded->find("ARC") == std::string::npos) {
        return fail("curve load_dxf_source failed");
    }

    error.clear();
    const auto curve_polylines = parse_dxf(*curve_loaded, &error);
    if (!error.empty() || curve_polylines.size() != 5) {
        return fail("curve parse_dxf failed");
    }

    auto curve_document = normalize_document(build_topology(curve_polylines));
    if (curve_document.outer_contours.size() != 2 || !curve_document.holes.empty()) {
        return fail("curve topology classification failed");
    }
    if (!curve_document.geometry.is_object() || !curve_document.geometry.contains("r") || curve_document.geometry["r"].size() != 2) {
        return fail("curve semantic geometry should be preserved");
    }
    bool saw_circle = false;
    bool saw_arc = false;
    for (const auto &path : curve_polylines) {
        for (const auto &primitive : path.primitives) {
            if (!primitive.is_array() || primitive.empty() || !primitive[0].is_string()) {
                continue;
            }
            const auto type = primitive[0].get<std::string>();
            saw_circle = saw_circle || type == "C";
            saw_arc = saw_arc || type == "A";
        }
    }
    if (!saw_circle || !saw_arc) {
        return fail("curve semantic geometry should keep circle and arc primitives");
    }

    error.clear();
    const auto negative_ocs_paths = parse_dxf(build_negative_ocs_curve_dxf(), &error);
    if (!error.empty() || negative_ocs_paths.size() != 4) {
        return fail("negative OCS curves and legacy polyline should parse");
    }
    if (std::abs(negative_ocs_paths[1].polyline.vertices.back().x - 10.0) > 1e-9 ||
        std::abs(negative_ocs_paths[2].polyline.vertices.front().x - 18.0) > 1e-9) {
        return fail("negative OCS curves should be converted to WCS XY");
    }
    for (const auto &outer : curve_document.outer_contours) {
        if (outer.vertices.size() < 20 || signed_area(outer.vertices) <= 0.0) {
            return fail("curve discretization should preserve closed outer geometry");
        }
    }
    {
        const auto debug_cache_dir = std::filesystem::temp_directory_path() /
            ("contour_curve_debug_" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count())));
        ContourCacheStore debug_store(debug_cache_dir, true);
        const auto debug_contour_id = debug_store.put(*curve_loaded, curve_document, &curve_polylines);
        if (debug_contour_id.empty()) {
            std::filesystem::remove_all(debug_cache_dir);
            return fail("curve debug contour cache write failed");
        }
        const auto svg_path = debug_cache_dir / (debug_contour_id + ".svg");
        if (!std::filesystem::exists(svg_path)) {
            std::filesystem::remove_all(debug_cache_dir);
            return fail("curve debug contour svg sidecar missing");
        }
        std::string svg_text;
        {
            std::ifstream svg_input(svg_path, std::ios::binary);
            svg_text.assign(std::istreambuf_iterator<char>(svg_input), std::istreambuf_iterator<char>());
        }
        std::filesystem::remove_all(debug_cache_dir);
        std::size_t closed_path_count = 0;
        std::size_t marker = 0;
        while ((marker = svg_text.find("Z\" fill=\"none\"", marker)) != std::string::npos) {
            ++closed_path_count;
            ++marker;
        }
        if (closed_path_count != 1) {
            return fail("raw curve debug svg should only close the circle path");
        }
    }

    const auto bulge_temp = std::filesystem::temp_directory_path() / "contour_test_bulge.dxf";
    if (!write_temp_dxf(bulge_temp, build_bulge_dxf())) {
        return fail("failed to write bulge dxf");
    }

    descriptor.location = bulge_temp.string();
    error.clear();
    const auto bulge_loaded = load_dxf_source(descriptor, &error);
    if (!bulge_loaded.has_value() || bulge_loaded->find("LWPOLYLINE") == std::string::npos) {
        return fail("bulge load_dxf_source failed");
    }

    error.clear();
    const auto bulge_paths = parse_dxf(*bulge_loaded, &error);
    if (!error.empty() || bulge_paths.size() != 1) {
        return fail("bulge parse_dxf failed");
    }

    auto bulge_document = normalize_document(build_topology(bulge_paths));
    if (bulge_document.outer_contours.size() != 1 || !bulge_document.holes.empty()) {
        return fail("bulge topology classification failed");
    }
    if (!contains_primitive_type(bulge_paths, "LW")) {
        return fail("bulge semantic geometry should keep lwpolyline primitive");
    }
    const auto bulge_geometry_before = bulge_document.geometry.dump();
    const auto bulge_compact = serialize_compact_contour(bulge_document);
    const auto bulge_round_trip = deserialize_compact_contour(bulge_compact, &error);
    if (!bulge_round_trip.has_value() || bulge_round_trip->outer_contours.size() != 1 ||
        bulge_round_trip->geometry.dump() != bulge_geometry_before) {
        return fail("bulge round trip should preserve semantic geometry");
    }
    if (bulge_round_trip->outer_contours.front().vertices.size() <= 5 ||
        signed_area(bulge_round_trip->outer_contours.front().vertices) <= 0.0) {
        return fail("bulge discretization should keep a valid sampled loop");
    }

    const auto spline_temp = std::filesystem::temp_directory_path() / "contour_test_spline.dxf";
    if (!write_temp_dxf(spline_temp, build_spline_dxf())) {
        return fail("failed to write spline dxf");
    }

    descriptor.location = spline_temp.string();
    error.clear();
    const auto spline_loaded = load_dxf_source(descriptor, &error);
    if (!spline_loaded.has_value() || spline_loaded->find("SPLINE") == std::string::npos) {
        return fail("spline load_dxf_source failed");
    }

    error.clear();
    const auto spline_paths = parse_dxf(*spline_loaded, &error);
    if (!error.empty() || spline_paths.size() != 1) {
        return fail("spline parse_dxf failed");
    }

    auto spline_document = normalize_document(build_topology(spline_paths));
    if (spline_document.outer_contours.size() != 1 || !spline_document.holes.empty()) {
        return fail("spline topology classification failed");
    }
    if (!contains_primitive_type(spline_paths, "S")) {
        return fail("spline semantic geometry should keep spline primitive");
    }
    const auto spline_geometry_before = spline_document.geometry.dump();
    const auto spline_compact = serialize_compact_contour(spline_document);
    const auto spline_round_trip = deserialize_compact_contour(spline_compact, &error);
    if (!spline_round_trip.has_value() || spline_round_trip->outer_contours.size() != 1 ||
        spline_round_trip->geometry.dump() != spline_geometry_before) {
        return fail("spline round trip should preserve semantic geometry");
    }
    if (spline_round_trip->outer_contours.front().vertices.size() < 16 ||
        signed_area(spline_round_trip->outer_contours.front().vertices) <= 0.0) {
        return fail("spline discretization should keep a valid closed loop");
    }

    const auto ellipse_temp = std::filesystem::temp_directory_path() / "contour_test_ellipse.dxf";
    if (!write_temp_dxf(ellipse_temp, build_ellipse_dxf())) {
        return fail("failed to write ellipse dxf");
    }

    descriptor.location = ellipse_temp.string();
    error.clear();
    const auto ellipse_loaded = load_dxf_source(descriptor, &error);
    if (!ellipse_loaded.has_value() || ellipse_loaded->find("ELLIPSE") == std::string::npos) {
        return fail("ellipse load_dxf_source failed");
    }

    error.clear();
    const auto ellipse_paths = parse_dxf(*ellipse_loaded, &error);
    if (!error.empty() || ellipse_paths.size() != 1) {
        return fail("ellipse parse_dxf failed");
    }

    auto ellipse_document = normalize_document(build_topology(ellipse_paths));
    if (ellipse_document.outer_contours.size() != 1 || !ellipse_document.holes.empty()) {
        return fail("ellipse topology classification failed");
    }
    if (!contains_primitive_type(ellipse_paths, "E")) {
        return fail("ellipse semantic geometry should keep ellipse primitive");
    }
    if (ellipse_document.outer_contours.front().vertices.size() < 24 ||
        signed_area(ellipse_document.outer_contours.front().vertices) <= 0.0) {
        return fail("ellipse discretization should keep a valid closed loop");
    }

    const auto line_temp = std::filesystem::temp_directory_path() / "contour_test_lines.dxf";
    const std::string line_dxf =
        "0\nSECTION\n2\nENTITIES\n"
        "0\nLINE\n8\nCUT\n10\n0\n20\n0\n11\n10\n21\n0\n"
        "0\nLINE\n8\nCUT\n10\n10\n20\n0\n11\n10\n21\n10\n"
        "0\nLINE\n8\nCUT\n10\n10\n20\n10\n11\n0\n21\n10\n"
        "0\nLINE\n8\nCUT\n10\n0\n20\n10\n11\n0\n21\n0\n"
        "0\nENDSEC\n0\nEOF\n";
    if (!write_temp_dxf(line_temp, line_dxf)) {
        return fail("failed to write line-segment dxf");
    }

    descriptor.location = line_temp.string();
    error.clear();
    const auto line_loaded = load_dxf_source(descriptor, &error);
    if (!line_loaded.has_value() || line_loaded->find("LINE") == std::string::npos) {
        return fail("line load_dxf_source failed");
    }

    error.clear();
    const auto line_polylines = parse_dxf(*line_loaded, &error);
    if (!error.empty() || line_polylines.size() != 4) {
        return fail("line parse_dxf failed");
    }

    auto line_document = normalize_document(build_topology(line_polylines));
    if (line_document.outer_contours.size() != 1 || line_document.holes.size() != 0) {
        return fail("line topology stitching failed");
    }
    if (line_document.outer_contours.front().vertices.size() < 5 ||
        signed_area(line_document.outer_contours.front().vertices) <= 0.0) {
        return fail("line topology loop should be closed and normalized");
    }

    const auto compact = serialize_compact_contour(document);
    const auto round_trip = deserialize_compact_contour(compact, &error);
    if (!round_trip.has_value() || round_trip->outer_contours.size() != 1 || round_trip->holes.size() != 1) {
        return fail("round trip failed");
    }
    if (!round_trip->geometry.is_object() || !round_trip->geometry.contains("r") || round_trip->geometry["r"].size() != 2) {
        return fail("round trip should preserve semantic geometry");
    }

    const auto complex_temp = std::filesystem::temp_directory_path() / "contour_test_complex.dxf";
    const auto complex_dxf = build_dxf({
        {"CUT-A", {{0.0, 0.0}, {40.0, 0.0}, {40.0, 20.0}, {0.0, 20.0}}},
        {"HOLE-A", {{6.0, 6.0}, {6.0, 14.0}, {14.0, 14.0}, {14.0, 6.0}}},
        {"CUT-B", {{60.0, 0.0}, {100.0, 0.0}, {100.0, 30.0}, {60.0, 30.0}}},
        {"HOLE-B", {{68.0, 8.0}, {68.0, 22.0}, {92.0, 22.0}, {92.0, 8.0}}},
    });
    if (!write_temp_dxf(complex_temp, complex_dxf)) {
        return fail("failed to write complex dxf");
    }

    descriptor.location = complex_temp.string();
    error.clear();
    const auto complex_loaded = load_dxf_source(descriptor, &error);
    if (!complex_loaded.has_value() || complex_loaded->find("CUT-B") == std::string::npos) {
        return fail("complex load_dxf_source failed");
    }

    error.clear();
    const auto complex_polylines = parse_dxf(*complex_loaded, &error);
    if (!error.empty() || complex_polylines.size() != 4) {
        return fail("complex parse_dxf failed");
    }

    const auto e009_path = find_dxf_by_ascii_prefix("E009-22-01-003");
    if (!e009_path.has_value()) {
        return fail("failed to locate E009 dxf test input");
    }
    std::cout << "DIAGNOSTIC E009 ACTUAL PATH: " << e009_path->string() << std::endl;

    descriptor.location = utf8_string_from_path(*e009_path);
    error.clear();
    const auto e009_loaded = load_dxf_source(descriptor, &error);
    if (!e009_loaded.has_value() || e009_loaded->empty() || !error.empty()) {
        return fail("E009 load_dxf_source failed");
    }

    error.clear();
    const auto e009_polylines = parse_dxf(*e009_loaded, &error);
    if (e009_polylines.empty() || !error.empty()) {
        return fail("E009 parse_dxf should produce contour paths");
    }

    auto complex_document = normalize_document(build_topology(complex_polylines));
    if (complex_document.outer_contours.size() != 2 || complex_document.holes.size() != 2) {
        return fail("complex topology classification failed");
    }
    if (complex_document.outer_contours[0].layer != "CUT-A" || complex_document.outer_contours[1].layer != "CUT-B" ||
        complex_document.holes[0].layer != "HOLE-A" || complex_document.holes[1].layer != "HOLE-B") {
        return fail("complex layer preservation failed");
    }
    if (signed_area(complex_document.outer_contours[0].vertices) <= 0.0 ||
        signed_area(complex_document.outer_contours[1].vertices) <= 0.0 ||
        signed_area(complex_document.holes[0].vertices) >= 0.0 ||
        signed_area(complex_document.holes[1].vertices) >= 0.0) {
        return fail("complex orientation normalization failed");
    }

    const auto complex_compact = serialize_compact_contour(complex_document);
    const auto complex_round_trip = deserialize_compact_contour(complex_compact, &error);
    if (!complex_round_trip.has_value() || complex_round_trip->outer_contours.size() != 2 ||
        complex_round_trip->holes.size() != 2) {
        return fail("complex round trip failed");
    }

    {
        const auto debug_cache_dir = std::filesystem::temp_directory_path() /
            ("contour_cache_debug_" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count())));
        ContourCacheStore debug_store(debug_cache_dir, true);
        const auto debug_contour_id = debug_store.put(dxf, document);
        if (debug_contour_id.empty()) {
            std::filesystem::remove_all(debug_cache_dir);
            return fail("debug contour cache write failed");
        }
        const auto svg_path = debug_cache_dir / (debug_contour_id + ".svg");
        if (!std::filesystem::exists(svg_path)) {
            std::filesystem::remove_all(debug_cache_dir);
            return fail("debug contour svg sidecar missing");
        }
        std::string svg_text;
        {
            std::ifstream svg_input(svg_path, std::ios::binary);
            svg_text.assign(std::istreambuf_iterator<char>(svg_input), std::istreambuf_iterator<char>());
        }
        std::filesystem::remove_all(debug_cache_dir);
        if (svg_text.find("<svg") == std::string::npos || svg_text.find(debug_contour_id) == std::string::npos) {
            return fail("debug contour svg sidecar invalid");
        }
    }

    {
        httplib::Server http_server;
        http_server.Get("/sample.dxf", [&](const httplib::Request &, httplib::Response &res) {
            res.set_content(dxf, "text/plain");
        });
        const auto http_port = http_server.bind_to_any_port("127.0.0.1");
        if (http_port <= 0) {
            return fail("failed to bind http test server");
        }
        std::thread http_thread([&]() {
            http_server.listen_after_bind();
        });
        http_server.wait_until_ready();

        DxfAccessDescriptor http_descriptor;
        http_descriptor.kind = SourceKind::Url;
        http_descriptor.authorized_url = "http://127.0.0.1:" + std::to_string(http_port) + "/sample.dxf";
        http_descriptor.allowed_dxf_domains = {"127.0.0.1"};
        http_descriptor.morder_no = "HTTP-001";
        http_descriptor.max_bytes = 1024 * 1024;
        http_descriptor.download_timeout_seconds = 5;

        error.clear();
        const auto http_loaded = load_dxf_source(http_descriptor, &error);
        http_server.stop();
        http_thread.join();
        if (!http_loaded.has_value() || http_loaded->find("CUT") == std::string::npos || !error.empty()) {
            return fail("http dxf download failed");
        }

        DxfAccessDescriptor subdomain_descriptor;
        subdomain_descriptor.kind = SourceKind::Url;
        subdomain_descriptor.authorized_url = "http://api.files.example.com:65535/sample.dxf";
        subdomain_descriptor.allowed_dxf_domains = {"example.com"};
        subdomain_descriptor.morder_no = "HTTP-002";
        subdomain_descriptor.max_bytes = 1024 * 1024;
        subdomain_descriptor.download_timeout_seconds = 5;

        error.clear();
        const auto subdomain_loaded = load_dxf_source(subdomain_descriptor, &error);
        if (subdomain_loaded.has_value() || error.find("not allowed") != std::string::npos || error.find("whitelist") != std::string::npos) {
            return fail("parent domain whitelist should allow subdomain host matching");
        }
    }

    {
        httplib::Server http_server;
        http_server.Get("/sample.dxf", [&](const httplib::Request &, httplib::Response &res) {
            res.set_content(dxf, "text/plain");
        });
        const auto http_port = http_server.bind_to_any_port("127.0.0.1");
        if (http_port <= 0) {
            return fail("failed to bind second http test server");
        }
        std::thread http_thread([&]() {
            http_server.listen_after_bind();
        });
        http_server.wait_until_ready();

        DxfAccessDescriptor any_port_descriptor;
        any_port_descriptor.kind = SourceKind::Url;
        any_port_descriptor.authorized_url = "http://127.0.0.1:" + std::to_string(http_port) + "/sample.dxf";
        any_port_descriptor.allowed_dxf_domains = {"127.0.0.1"};
        any_port_descriptor.morder_no = "HTTP-003";
        any_port_descriptor.max_bytes = 1024 * 1024;
        any_port_descriptor.download_timeout_seconds = 5;

        error.clear();
        const auto any_port_loaded = load_dxf_source(any_port_descriptor, &error);
        if (!any_port_loaded.has_value() || any_port_loaded->find("CUT") == std::string::npos || !error.empty()) {
            http_server.stop();
            http_thread.join();
            return fail("host-only whitelist should allow non-default port");
        }

        DxfAccessDescriptor explicit_port_descriptor = any_port_descriptor;
        explicit_port_descriptor.allowed_dxf_domains = {"127.0.0.1:" + std::to_string(http_port)};

        error.clear();
        const auto explicit_port_loaded = load_dxf_source(explicit_port_descriptor, &error);
        if (!explicit_port_loaded.has_value() || explicit_port_loaded->find("CUT") == std::string::npos || !error.empty()) {
            http_server.stop();
            http_thread.join();
            return fail("explicit port whitelist should allow matching effective port");
        }

        DxfAccessDescriptor wrong_port_descriptor = any_port_descriptor;
        wrong_port_descriptor.allowed_dxf_domains = {"127.0.0.1:80"};

        error.clear();
        const auto wrong_port_loaded = load_dxf_source(wrong_port_descriptor, &error);

        http_server.stop();
        http_thread.join();

        if (wrong_port_loaded.has_value() || error.find("not allowed") == std::string::npos) {
            return fail("explicit port whitelist should reject different port");
        }
    }

    {
        const std::string chinese_name = "contour-\xE6\xBB\x91\xE5\x9D\x97-01.dxf";
        const auto temp_dir = std::filesystem::temp_directory_path() /
            ("contour_utf8_" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count())));
#if defined(_WIN32)
#if defined(__cpp_lib_char8_t)
        const auto temp_path = temp_dir / std::filesystem::path(reinterpret_cast<const char8_t*>(chinese_name.c_str()));
#else
        const auto temp_path = temp_dir / std::filesystem::u8path(chinese_name);
#endif
#else
        const auto temp_path = temp_dir / std::filesystem::path(chinese_name);
#endif
        std::filesystem::create_directories(temp_dir);
        if (!write_temp_dxf(temp_path, dxf)) {
            std::filesystem::remove_all(temp_dir);
            return fail("failed to write utf8 local dxf");
        }

        DxfAccessDescriptor file_descriptor;
        file_descriptor.kind = SourceKind::LocalPath;
        file_descriptor.canonical_path = path_to_file_url(temp_path);
        file_descriptor.morder_no = "FILE-UTF8-001";
        file_descriptor.max_bytes = 1024 * 1024;

        error.clear();
        const auto file_loaded = load_dxf_source(file_descriptor, &error);
        if (!file_loaded.has_value() || *file_loaded != dxf || !error.empty()) {
            std::filesystem::remove_all(temp_dir);
            return fail("file url utf8 local dxf load failed");
        }

        httplib::Server utf8_http_server;
        if (!utf8_http_server.set_mount_point("/", temp_dir.string())) {
            std::filesystem::remove_all(temp_dir);
            return fail("failed to mount utf8 http test directory");
        }
        const auto utf8_http_port = utf8_http_server.bind_to_any_port("127.0.0.1");
        if (utf8_http_port <= 0) {
            std::filesystem::remove_all(temp_dir);
            return fail("failed to bind utf8 http test server");
        }
        std::thread utf8_http_thread([&]() {
            utf8_http_server.listen_after_bind();
        });
        utf8_http_server.wait_until_ready();

        DxfAccessDescriptor utf8_http_descriptor;
        utf8_http_descriptor.kind = SourceKind::Url;
        utf8_http_descriptor.authorized_url = "http://127.0.0.1:" + std::to_string(utf8_http_port) + "/" + chinese_name;
        utf8_http_descriptor.allowed_dxf_domains = {"127.0.0.1"};
        utf8_http_descriptor.morder_no = "HTTP-UTF8-001";
        utf8_http_descriptor.max_bytes = 1024 * 1024;
        utf8_http_descriptor.download_timeout_seconds = 5;

        error.clear();
        const auto utf8_http_loaded = load_dxf_source(utf8_http_descriptor, &error);

        utf8_http_server.stop();
        utf8_http_thread.join();
        std::filesystem::remove_all(temp_dir);

        if (!utf8_http_loaded.has_value() || *utf8_http_loaded != dxf || !error.empty()) {
            return fail("http utf8 filename dxf download failed");
        }
    }

    {
        const auto https_cert_path = std::filesystem::temp_directory_path() / "contour_https_cert.pem";
        const auto https_key_path = std::filesystem::temp_directory_path() / "contour_https_key.pem";
        const auto https_script_path = write_temp_https_server_script();
        std::error_code ec;
        std::filesystem::remove(https_cert_path, ec);
        std::filesystem::remove(https_key_path, ec);
        if (!write_temp_https_bundle(https_cert_path, https_key_path)) {
            return fail("failed to create https test certificate");
        }

        RunningPythonServer server{};
        int port = 0;
        if (!start_python_https_server(https_script_path, https_cert_path, https_key_path, &server, &port)) {
            std::filesystem::remove(https_script_path, ec);
            std::filesystem::remove(https_cert_path, ec);
            std::filesystem::remove(https_key_path, ec);
            return fail("failed to start https test server");
        }

        DxfAccessDescriptor https_descriptor;
        https_descriptor.kind = SourceKind::Url;
        https_descriptor.authorized_url = "https://localhost:" + std::to_string(port) + "/sample.dxf";
        https_descriptor.allowed_dxf_domains = {"localhost"};
        https_descriptor.https_download_enabled = true;
        https_descriptor.https_ca_cert_path = https_cert_path.string();
        https_descriptor.morder_no = "HTTPS-001";
        https_descriptor.max_bytes = 1024 * 1024;
        https_descriptor.download_timeout_seconds = 5;

        error.clear();
        const auto https_loaded = load_dxf_source(https_descriptor, &error);

        stop_python_https_server(&server);
        std::filesystem::remove(https_script_path, ec);
        std::filesystem::remove(https_cert_path, ec);
        std::filesystem::remove(https_key_path, ec);

        if (!https_loaded.has_value() || https_loaded->find("CUT") == std::string::npos || !error.empty()) {
            return fail("https dxf download failed");
        }
    }

    ContourCacheStore complex_cache;
    const auto complex_key = complex_cache.put(*complex_loaded, complex_document);
    if (complex_key.empty() || complex_key != sha256_hex(*complex_loaded) || !complex_cache.contains_by_id(complex_key) ||
        !complex_cache.load_by_id(complex_key).has_value()) {
        return fail("complex cache failed");
    }

    error.clear();
    const std::string malformed_body = "CTR3\n{bad-json}\n";
    const std::string malformed_payload = malformed_body + "CRC32 " + crc32_hex(malformed_body) + "\n";
    const auto malformed_round_trip = deserialize_compact_contour(malformed_payload, &error);
    if (malformed_round_trip.has_value() || error.empty()) {
        return fail("malformed payload handling failed");
    }

    error.clear();
    const std::string legacy_body = "CTR1\n1 0\nO CUT|4|0,0|5,0|5,5|0,5\n";
    const std::string legacy_payload = legacy_body + "CRC32 " + crc32_hex(legacy_body) + "\n";
    const auto legacy_round_trip = deserialize_compact_contour(legacy_payload, &error);
    if (legacy_round_trip.has_value() || error.empty()) {
        return fail("legacy contour cache version should be rejected");
    }

    ContourCacheStore cache;
    const auto key = cache.put(*loaded, document);
    if (key.empty() || key != sha256_hex(*loaded) || !cache.contains_by_id(key) || !cache.load_by_id(key).has_value()) {
        return fail("cache failed");
    }

    {
        const auto empty_cache_dir = std::filesystem::temp_directory_path() /
            ("contour_cache_empty_" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count())));
        std::filesystem::create_directories(empty_cache_dir);
        const auto empty_key = sha256_hex("empty-doc");
        std::ofstream output(empty_cache_dir / (empty_key + ".ctr"), std::ios::binary | std::ios::trunc);
        output << serialize_compact_contour(ContourDocument{});
        output.close();

        ContourCacheStore empty_cache(empty_cache_dir);
        if (empty_cache.load_by_id(empty_key).has_value()) {
            std::filesystem::remove_all(empty_cache_dir);
            return fail("empty cached document should be rejected");
        }
        std::filesystem::remove_all(empty_cache_dir);
    }

    {
        const auto blocked_path = std::filesystem::temp_directory_path() /
            ("contour_cache_blocked_" + std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count())));
        {
            std::ofstream blocker(blocked_path, std::ios::binary | std::ios::trunc);
            if (!blocker) {
                return fail("failed to create blocked cache path");
            }
            blocker << "blocked";
        }

        ContourCacheStore blocked_cache(blocked_path);
        const auto blocked_key = blocked_cache.put(*loaded, document);
        if (!blocked_key.empty()) {
            std::filesystem::remove(blocked_path);
            return fail("blocked cache write should fail");
        }
        std::filesystem::remove(blocked_path);
    }

    std::filesystem::remove(complex_temp);
    std::filesystem::remove(temp);
    return EXIT_SUCCESS;
}
