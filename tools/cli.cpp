// firn-cli: the program's actions from a shell. It speaks the same socket
// the in-app driver listens on, so anything the API can do can be scripted
// without a mouse, and `describe` says what that is.
//
//   firn-cli describe                       every action, with its parameters
//   firn-cli do layer.new                   run an action
//   firn-cli do image.resize '{"width":800}'
//   firn-cli state                          what is open, as JSON
//   firn-cli shot out.png                   save what the window shows
//   firn-cli raw 'click 10 20' ...        the driver's own wire steps
//   firn-cli --launch [file] ...            start the app first and wait for it
//
// The socket is $FIRN_DRIVE, or /tmp/firn-drive.sock (%TEMP%\firn-drive.sock
// on Windows, where it is the driver's address file: app/src/DriveAddress.h).
#ifdef _WIN32
#include "DriveAddress.h"   // winsock2.h, which has to come before windows.h
#include <windows.h>
#endif
#include <cctype>
#include <cerrno>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <iterator>
#include <limits.h>
#include "firn/json.h"
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket kNoSocket = INVALID_SOCKET;
void close_socket(Socket s) { closesocket(s); }
void sleep_ms(int ms) { Sleep(static_cast<DWORD>(ms)); }
#else
using Socket = int;
constexpr Socket kNoSocket = -1;
void close_socket(Socket s) { close(s); }
void sleep_ms(int ms) { usleep(static_cast<useconds_t>(ms) * 1000); }
#endif

std::string socket_path() {
    if (const char* env = std::getenv("FIRN_DRIVE")) return env;
#ifdef _WIN32
    char tmp[MAX_PATH + 1];
    const DWORD n = GetTempPathA(sizeof(tmp), tmp);   // ends in a backslash
    if (n > 0 && n < sizeof(tmp)) return std::string(tmp, n) + "firn-drive.sock";
#endif
    return "/tmp/firn-drive.sock";
}

#ifdef _WIN32
Socket connect_once(const std::string& path) { return drive_address::connect(path); }

// No retries: the address file is written only once the port listens, and
// Windows already retries a refused loopback connection for a second or two.
Socket connect_to(const std::string& path) { return connect_once(path); }

// Starts the app in the background and waits for it to answer.
Socket launch(const std::string& path) {
    const char* exe = std::getenv("FIRN_APP");
    std::string binary = exe ? exe : "firn.exe";
    if (!exe) {
        // Prefer a build beside this tool: ../app (single-config generators),
        // ../../app/<Config> (Visual Studio), or the same folder (an install).
        char self[MAX_PATH];
        const DWORD n = GetModuleFileNameA(nullptr, self, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            const std::string me(self, n);
            const std::string dir = me.substr(0, me.find_last_of("\\/"));
            const std::string config = dir.substr(dir.find_last_of("\\/") + 1);
            for (const std::string& candidate : {dir + "\\..\\app\\firn.exe", dir + "\\..\\..\\app\\" + config + "\\firn.exe", dir + "\\firn.exe"}) {
                if (GetFileAttributesA(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) { binary = candidate; break; }
            }
        }
    }
    // Reuse an already running instance on this explicit socket.
    if (const Socket existing = connect_to(path); existing != kNoSocket) return existing;
    _putenv_s("FIRN_DRIVE", path.c_str());
    if (!std::getenv("FIRN_SHARED_INPUT")) _putenv_s("FIRN_SHARED_INPUT", "1");
    if (!std::getenv("FIRN_WINDOW")) _putenv_s("FIRN_WINDOW", "1280x800");
    std::string cmd = "\"" + binary + "\"";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    // No inherited handles: a caller capturing this tool's output would
    // otherwise wait on the app, which holds its pipes open until it exits.
    if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS,
                        nullptr, nullptr, &si, &pi))
        return kNoSocket;
    CloseHandle(pi.hThread);
    Socket result = kNoSocket;
    for (int i = 0; i < 400; ++i) {   // up to 20 seconds
        result = connect_to(path);
        if (result != kNoSocket || WaitForSingleObject(pi.hProcess, 50) != WAIT_TIMEOUT) break;
    }
    CloseHandle(pi.hProcess);
    return result;
}
#else
Socket connect_once(const std::string& path) {
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) { close(fd); return -1; }
    std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path.c_str());
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) { close(fd); return -1; }
#ifdef SO_NOSIGPIPE
    const int no_sigpipe = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif
    return fd;
}

// A one-client-per-frame server may briefly fill its accept queue during
// back-to-back CLI calls. Cocoa can report that as ECONNREFUSED.
Socket connect_to(const std::string& path) {
    for (int attempt = 0; attempt < 10; ++attempt) {
        const Socket fd = connect_once(path);
        if (fd >= 0) return fd;
        if (errno != ECONNREFUSED && errno != EAGAIN && errno != EINTR) break;
        sleep_ms(20);
    }
    return -1;
}

// Starts the app in the background and waits for it to answer.
Socket launch(const std::string& path) {
    const char* exe = std::getenv("FIRN_APP");
    std::string binary = exe ? exe : "firn";
    if (!exe) {
        // Prefer a build sitting beside this tool.
        char self[4096];
#ifdef __APPLE__
        uint32_t size = sizeof(self);
        const ssize_t n = _NSGetExecutablePath(self, &size) == 0 ? static_cast<ssize_t>(std::strlen(self)) : -1;
#else
        const ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
#endif
        if (n > 0) {
            self[n] = 0;
            std::string dir(self);
            dir = dir.substr(0, dir.find_last_of('/'));
            struct stat st {};
            if (stat((dir + "/../app/firn").c_str(), &st) == 0) binary = dir + "/../app/firn";
            else if (stat((dir + "/firn").c_str(), &st) == 0) binary = dir + "/firn";
#ifdef __APPLE__
            else if (stat("/Applications/Firn.app/Contents/MacOS/firn", &st) == 0) binary = "/Applications/Firn.app/Contents/MacOS/firn";
            else if (const char* home = std::getenv("HOME"); home && stat((std::string(home) + "/Applications/Firn.app/Contents/MacOS/firn").c_str(), &st) == 0)
                binary = std::string(home) + "/Applications/Firn.app/Contents/MacOS/firn";
#endif
        }
    }
    // Reuse an already running instance on this explicit socket.
    if (const int existing = connect_to(path); existing >= 0) return existing;
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        setsid();
        setenv("FIRN_DRIVE", path.c_str(), 1);
        setenv("FIRN_SHARED_INPUT", "1", 0);
        if (!std::getenv("FIRN_WINDOW")) setenv("FIRN_WINDOW", "1280x800", 1);
        const int null = open("/dev/null", O_RDWR);
        if (null >= 0) { dup2(null, 0); dup2(null, 1); dup2(null, 2); if (null > 2) close(null); }
        execlp(binary.c_str(), binary.c_str(), nullptr);
        _exit(127);
    }
    for (int i = 0; i < 400; ++i) {   // up to 20 seconds
        const Socket fd = connect_once(path);
        if (fd >= 0) return fd;
        if (waitpid(pid, nullptr, WNOHANG) == pid) break;
        sleep_ms(50);
    }
    return -1;
}
#endif

// Sends one line and returns the reply, which the app writes once the frames
// for that command have run.
bool exchange(Socket fd, const std::string& line, std::string& reply) {
    const std::string out = line + "\n";
    size_t off = 0;
    while (off < out.size()) {
#ifdef _WIN32
        const int n = send(fd, out.data() + off, static_cast<int>(out.size() - off), 0);
#else
        const ssize_t n = send(fd, out.data() + off, out.size() - off,
#ifdef MSG_NOSIGNAL
                               MSG_NOSIGNAL
#else
                               0
#endif
        );
#endif
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    reply.clear();
    char buf[4096];
    while (reply.find('\n') == std::string::npos) {
#ifdef _WIN32
        const int n = recv(fd, buf, sizeof(buf), 0);
#else
        const ssize_t n = read(fd, buf, sizeof(buf));
#endif
        if (n <= 0) return false;
        reply.append(buf, static_cast<size_t>(n));
    }
    reply.erase(reply.find('\n'));
    return true;
}

using firn::json::Value;

int usage(bool help = false) {
    std::fputs(
        "usage: firn-cli [--socket PATH] [--launch [IMAGE]] [COMMAND]\n"
        "  --launch              start or reuse Firn, open IMAGE if given, default to state\n"
        "  list [QUERY]          search action names and summaries\n"
        "  describe [NAME]       all schemas or one named action, as JSON\n"
        "  do NAME [JSON]        run an action, use - to read JSON from stdin\n"
        "  do NAME KEY=VALUE ... numbers, booleans, arrays, objects or plain text\n"
        "  do NAME --file PATH   read JSON parameters from a file or - for stdin\n"
        "  state                 documents, tools, layers, selection and viewport\n"
        "  ui [QUERY]            inspect visible controls and bounds, as JSON\n"
        "  click LABEL [WINDOW]  click a unique enabled control by exact label\n"
        "  shot PATH             save the window as a PNG\n"
        "  raw STEP [STEP ...]   replay driver input, e.g. 'key k ctrl' 'type resize'\n"
        "  quit                  exit and discard any unsaved changes\n\n"
        "  firn-cli --launch photo.jpg state\n"
        "  firn-cli do image.resize width=800 filter=lanczos\n"
        "  firn-cli do file.save_as path=preview.png\n", help ? stdout : stderr);
    return help ? 0 : 2;
}

bool parameters(int count, char** args, Value& params, std::string& error) {
    params = Value::object();
    if (!count) return true;
    const std::string first = args[0];
    std::string input;
    if (first == "--file" || first == "-") {
        if (count != (first == "-" ? 1 : 2)) { error = "expected --file PATH or -"; return false; }
        const std::string path = args[count - 1];
        std::ifstream file;
        if (path != "-") {
            file.open(path, std::ios::binary);
            if (!file) { error = "cannot read " + path; return false; }
        }
        std::istream& in = path == "-" ? std::cin : file;
        input.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    } else if (first.find('=') < first.find_first_of(" {\r\t\n")) {
        for (int i = 0; i < count; ++i) {
            const std::string pair = args[i];
            const auto eq = pair.find('=');
            if (eq == std::string::npos || eq == 0) { error = "expected KEY=VALUE"; return false; }
            const std::string key = pair.substr(0, eq), raw = pair.substr(eq + 1);
            if (params.find(key)) { error = "duplicate parameter " + key; return false; }
            Value value;
            if (!firn::json::parse(raw, value)) value = Value::string(raw);
            params.set(key, std::move(value));
        }
        return true;
    } else {
        if (count != 1) { error = "expected a JSON object or KEY=VALUE pairs"; return false; }
        input = first;
    }
    if (!firn::json::parse(input, params, &error) || !params.is_object()) {
        error = "parameters must be a JSON object" + (error.empty() ? "" : ": " + error);
        return false;
    }
    return true;
}

// A path on the command line belongs to this shell, even when the editor
// was started from another directory. Leave the wire protocol unchanged.
std::string action(const std::string& name, Value params) {
    if (name.starts_with("file.") || name == "app.screenshot") {
        const auto& path = params.get("path");
        if (path.is_string() && !path.str.empty())
            params.set("path", Value::string(std::filesystem::absolute(path.str).string()));
    }
    return "do " + name + " " + firn::json::dump(params);
}

bool request(Socket fd, const std::string& line, std::string& payload) {
    std::string reply;
    if (!exchange(fd, line, reply)) {
        std::fprintf(stderr, "firn-cli: the program stopped answering\n");
        return false;
    }
    payload = reply.starts_with("ok ") ? reply.substr(3) : reply;
    if (payload.starts_with("result ")) payload.erase(0, 7);
    if (payload.starts_with("error")) {
        std::fprintf(stderr, "%s\n", payload.c_str());
        return false;
    }
    return true;
}

int list_actions(const std::string& payload, const std::string& query) {
    Value result;
    if (!firn::json::parse(payload, result) || !result.get("actions").is_array()) {
        std::fprintf(stderr, "firn-cli: invalid action catalogue\n");
        return 1;
    }
    auto lower = [](std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    const std::string filter = lower(query);
    for (const Value& entry : result.get("actions").arr) {
        const auto& name = entry.get("name").str;
        const auto& summary = entry.get("summary").str;
        if (filter.empty() || lower(name + " " + summary).find(filter) != std::string::npos)
            std::printf("%-30s %s\n", name.c_str(), summary.c_str());
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) try {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { std::fprintf(stderr, "firn-cli: Winsock did not start\n"); return 1; }
#endif
    std::string path = socket_path(), image, query;
    bool do_launch = false;
    int i = 1;
    for (; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") return usage(true);
        if (arg == "--socket" && i + 1 < argc) path = argv[++i];
        else if (arg == "--launch" && !do_launch) {
            do_launch = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                const std::string next = argv[i + 1];
                if (next != "do" && next != "describe" && next != "list" && next != "state" &&
                    next != "quit" && next != "ui" && next != "click" && next != "shot" && next != "raw")
                    image = argv[++i];
            }
        } else break;
    }
    if (i == argc && !do_launch) return usage();
    const std::string verb = i < argc ? argv[i++] : "state";
    const int remaining = argc - i;
    std::vector<std::string> lines;
    auto params = Value::object();
    if ((verb == "describe" || verb == "list") && remaining <= 1) {
        if (remaining && verb == "describe") params.set("name", Value::string(argv[i]));
        if (remaining && verb == "list") query = argv[i];
        lines.push_back(action("app.describe", params));
    } else if (verb == "state" && !remaining) lines.push_back("state_json");
    else if (verb == "quit" && !remaining) lines.push_back("quit");
    else if (verb == "shot" && remaining == 1) {
        params.set("path", Value::string(argv[i]));
        lines.push_back(action("app.screenshot", params));
    } else if (verb == "ui" && remaining <= 1) {
        if (remaining) params.set("query", Value::string(argv[i]));
        lines.push_back(action("app.ui", params));
    } else if (verb == "click" && (remaining == 1 || remaining == 2)) {
        params.set("label", Value::string(argv[i]));
        if (remaining == 2) params.set("window", Value::string(argv[i + 1]));
        lines.push_back(action("app.click", params));
    } else if (verb == "do" && remaining) {
        const std::string name = argv[i++];
        if (name.empty() || name.find_first_of(" \r\n\t") != std::string::npos) return usage();
        std::string error;
        if (!parameters(argc - i, argv + i, params, error)) {
            std::fprintf(stderr, "firn-cli: %s\n", error.c_str());
            return 2;
        }
        lines.push_back(action(name, std::move(params)));
    } else if (verb == "raw" && remaining) {
        for (; i < argc; ++i) {
            const std::string line = argv[i];
            if (line.empty() || line.find_first_of("\r\n") != std::string::npos) return usage();
            lines.push_back(line);
        }
    } else return usage();

    const Socket fd = do_launch ? launch(path) : connect_to(path);
    if (fd == kNoSocket) {
        std::fprintf(stderr, "firn-cli: no program listening on %s%s\n", path.c_str(),
                     do_launch ? " (it did not start)" : " (start it with FIRN_DRIVE set, or pass --launch)");
        return 1;
    }

    // Open through the same checked action for a fresh and a reused socket.
    // Never run the requested edit against the old image if opening failed.
    std::string payload;
    if (!image.empty()) {
        Value open = Value::object();
        open.set("path", Value::string(image));
        if (!request(fd, action("file.open", open), payload)) { close_socket(fd); return 1; }
    }
    int status = 0;
    for (const std::string& line : lines) {
        if (!request(fd, line, payload)) { status = 1; break; }
        if (verb == "list") status = list_actions(payload, query);
        else std::printf("%s\n", payload.c_str());
    }
    close_socket(fd);
    return status;
} catch (const std::exception& e) {
    std::fprintf(stderr, "firn-cli: %s\n", e.what());
    return 1;
}
