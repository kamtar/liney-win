#include "core/McpServer.h"

#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace liney {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr size_t kMaxHeaders = 8192;
constexpr size_t kMaxBody = 64 * 1024;
constexpr std::string_view kVersion = "2025-11-25";

bool supportedVersion(std::string_view version) {
    return version == kVersion || version == "2025-06-18" || version == "2025-03-26";
}

bool nonblocking(SOCKET socket) {
    u_long enabled = 1;
    return ioctlsocket(socket, FIONBIO, &enabled) == 0;
}

Json rpcReply(const Json& id) {
    Json response = Json::object();
    response.set("jsonrpc", Json::str("2.0"));
    response.set("id", id);
    return response;
}

Json rpcError(const Json& id, int code, const char* message) {
    Json response = rpcReply(id);
    Json error = Json::object();
    error.set("code", Json::number(code));
    error.set("message", Json::str(message));
    response.set("error", std::move(error));
    return response;
}

const char* kTools = R"json({"tools":[
  {"name":"terminal_get_active","description":"Get the ID and title of the shell pane selected by the user in Liney.","inputSchema":{"type":"object","properties":{},"additionalProperties":false}},
  {"name":"terminal_read","description":"Read the selected pane's visible terminal screen as text. Use terminal_get_active to get its ID.","inputSchema":{"type":"object","properties":{"terminalId":{"type":"string"}},"required":["terminalId"],"additionalProperties":false}},
  {"name":"terminal_send_input","description":"Send input to the selected pane as if typed. Include a carriage return to press Enter or U+0003 for Ctrl+C. Read the terminal after it has processed the input.","inputSchema":{"type":"object","properties":{"terminalId":{"type":"string"},"text":{"type":"string","minLength":1,"maxLength":4096}},"required":["terminalId","text"],"additionalProperties":false}},
  {"name":"sftp_list","description":"List up to 100 entries in a directory over the selected SSH pane's SFTP connection. Use '.' for the SFTP starting directory.","inputSchema":{"type":"object","properties":{"terminalId":{"type":"string"},"path":{"type":"string"}},"required":["terminalId","path"],"additionalProperties":false}},
  {"name":"sftp_read_file","description":"Read up to 32 KiB of a remote file as base64. Pass the returned nextOffset as offset to read the next chunk when eof is false.","inputSchema":{"type":"object","properties":{"terminalId":{"type":"string"},"path":{"type":"string"},"offset":{"type":"integer","minimum":0,"maximum":9007199254708223}},"required":["terminalId","path"],"additionalProperties":false}},
  {"name":"sftp_create_file","description":"Upload up to 32 KiB from base64 as a new remote file. The destination must not already exist. Use an empty base64 string to create an empty file.","inputSchema":{"type":"object","properties":{"terminalId":{"type":"string"},"path":{"type":"string"},"dataBase64":{"type":"string"}},"required":["terminalId","path","dataBase64"],"additionalProperties":false}},
  {"name":"sftp_rename","description":"Rename or move a remote path on the selected SSH connection. The destination must not already exist.","inputSchema":{"type":"object","properties":{"terminalId":{"type":"string"},"path":{"type":"string"},"destination":{"type":"string"}},"required":["terminalId","path","destination"],"additionalProperties":false}}
]})json";

const Json& toolDefinitions() {
    static const Json definitions = Json::parse(kTools);
    return definitions;
}

struct Request {
    std::string method;
    std::string path;
    std::unordered_map<std::string, std::string> headers;

    std::string_view header(const char* name) const {
        const auto it = headers.find(name);
        return it == headers.end() ? std::string_view{} : std::string_view(it->second);
    }
};

bool parseHeaders(std::string_view data, Request& request) {
    auto nextLine = [&]() {
        const auto end = data.find("\r\n");
        const auto line = data.substr(0, end);
        data.remove_prefix(end == std::string_view::npos ? data.size() : end + 2);
        return line;
    };
    const auto requestLine = nextLine();
    const auto first = requestLine.find(' ');
    const auto last = requestLine.rfind(' ');
    if (first == std::string_view::npos || first == last ||
        requestLine.substr(last + 1) != "HTTP/1.1")
        return false;
    request.method = requestLine.substr(0, first);
    request.path = requestLine.substr(first + 1, last - first - 1);
    while (!data.empty()) {
        auto line = nextLine();
        const auto colon = line.find(':');
        if (colon == 0 || colon == std::string_view::npos) return false;
        std::string name(line.substr(0, colon));
        for (char& ch : name) {
            if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
            if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                ch == '-' || ch == '_'))
                return false;
        }
        line.remove_prefix(colon + 1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            line.remove_prefix(1);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t'))
            line.remove_suffix(1);
        for (const unsigned char ch : line)
            if (ch < 32 || ch == 127) return false;
        if (!request.headers.emplace(std::move(name), std::string(line)).second)
            return false;
    }
    return true;
}

} // namespace

struct McpServer::Impl {
    SOCKET listener = INVALID_SOCKET;
    bool networkStarted = false;
    int port = 0;
    std::function<bool()> wake;
    std::atomic<bool> stopping{false};
    std::thread worker;
    std::mutex mutex;
    std::condition_variable changed;
    struct ToolCall {
        std::string name;
        Json arguments;
        std::optional<McpToolReply> result;
    };
    std::optional<ToolCall> pending;

    ~Impl() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        changed.notify_one();
        if (worker.joinable()) worker.join();
        if (listener != INVALID_SOCKET) closesocket(listener);
        if (networkStarted) WSACleanup();
    }

    bool ready(SOCKET socket, bool write, Clock::time_point deadline) const {
        while (!stopping && Clock::now() < deadline) {
            fd_set sockets;
            FD_ZERO(&sockets);
            FD_SET(socket, &sockets);
            timeval interval{0, 50000};
            const int result = select(0, write ? nullptr : &sockets,
                                      write ? &sockets : nullptr, nullptr, &interval);
            if (result != 0) return result > 0 && !stopping;
        }
        return false;
    }

    bool receive(SOCKET socket, std::string& data, Clock::time_point deadline) const {
        if (!ready(socket, false, deadline)) return false;
        char buffer[4096];
        const int length = recv(socket, buffer, sizeof(buffer), 0);
        if (length <= 0) return false;
        data.append(buffer, length);
        return true;
    }

    void reply(SOCKET socket, std::string_view status, const std::string& body = {},
               std::string_view headers = {}) const {
        std::string data = "HTTP/1.1 ";
        data += status;
        data += "\r\nConnection: close\r\nCache-Control: no-store\r\n";
        data += headers;
        if (!body.empty()) data += "Content-Type: application/json\r\n";
        data += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
        const auto deadline = Clock::now() + 3s;
        size_t sent = 0;
        while (sent < data.size() && ready(socket, true, deadline)) {
            const int count = send(socket, data.data() + sent,
                                   static_cast<int>(data.size() - sent), 0);
            if (count <= 0) break;
            sent += count;
        }
        shutdown(socket, SD_SEND);
    }

    McpToolResult callTool(const std::string& name, const Json& arguments) {
        std::unique_lock lock(mutex);
        pending.emplace(ToolCall{name, arguments, std::nullopt});
        if (wake()) {
            changed.wait_for(lock, 2s, [this] { return stopping || pending->result; });
        }
        auto result = std::move(pending->result);
        pending.reset();
        lock.unlock();
        if (!result) return {"The Liney window is busy.", true};
        if (auto* immediate = std::get_if<McpToolResult>(&*result))
            return std::move(*immediate);
        auto& future = std::get<std::future<McpToolResult>>(*result);
        const auto deadline = Clock::now() + 20s;
        while (!stopping && Clock::now() < deadline) {
            if (future.wait_for(50ms) == std::future_status::ready) {
                try {
                    return future.get();
                } catch (const std::future_error&) {
                    return {"The SSH connection closed before SFTP completed.", true};
                }
            }
        }
        return {"SFTP did not respond in time. Check the remote path before retrying.", true};
    }

    void handleRpc(SOCKET socket, const std::string& body) {
        bool parsed = false;
        const bool utf8 = !body.empty() && MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, body.data(), static_cast<int>(body.size()),
            nullptr, 0) > 0;
        const Json request = utf8 ? Json::parse(body, &parsed) : Json();
        if (!parsed) {
            reply(socket, "400 Bad Request", rpcError(Json(), -32700, "Parse error").dump(0));
            return;
        }
        const Json& id = request["id"];
        const bool hasId = request.contains("id");
        const std::string method = request["method"].asString();
        if (request["jsonrpc"].asString() != "2.0" || method.empty() ||
            (hasId && id.type() != Json::Type::String && id.type() != Json::Type::Number)) {
            reply(socket, "400 Bad Request", rpcError(Json(), -32600, "Invalid request").dump(0));
            return;
        }
        if (!hasId) {
            reply(socket, "202 Accepted");
            return;
        }

        Json result = Json::object();
        if (method == "initialize") {
            std::string version = request["params"]["protocolVersion"].asString();
            if (!supportedVersion(version)) version = kVersion;
            result.set("protocolVersion", Json::str(std::move(version)));
            Json capabilities = Json::object();
            capabilities.set("tools", Json::object());
            result.set("capabilities", std::move(capabilities));
            Json info = Json::object();
            info.set("name", Json::str("Liney"));
            info.set("version", Json::str("1.0.0"));
            result.set("serverInfo", std::move(info));
        } else if (method == "tools/list") {
            result = toolDefinitions();
        } else if (method == "tools/call") {
            const Json& params = request["params"];
            const std::string name = params["name"].asString();
            const Json& arguments = params["arguments"];
            const auto& definitions = toolDefinitions()["tools"].items();
            const bool known = std::any_of(definitions.begin(),
                definitions.end(), [&name](const Json& tool) {
                    return tool["name"].asString() == name;
                });
            if (!known || (!arguments.isObject() && !arguments.isNull())) {
                reply(socket, "200 OK", rpcError(id, -32602, "Invalid tool or arguments").dump(0));
                return;
            }
            McpToolResult tool = callTool(name, arguments);
            Json content = Json::array();
            Json text = Json::object();
            text.set("type", Json::str("text"));
            text.set("text", Json::str(std::move(tool.text)));
            content.push(std::move(text));
            result.set("content", std::move(content));
            result.set("isError", Json::boolean(tool.error));
        } else if (method != "ping") {
            reply(socket, "200 OK", rpcError(id, -32601, "Method not found").dump(0));
            return;
        }
        Json response = rpcReply(id);
        response.set("result", std::move(result));
        reply(socket, "200 OK", response.dump(0));
    }

    void serve(SOCKET socket) {
        const auto deadline = Clock::now() + 3s;
        std::string data;
        size_t separator = std::string::npos;
        while (data.size() <= kMaxHeaders && receive(socket, data, deadline)) {
            separator = data.find("\r\n\r\n");
            if (separator != std::string::npos) break;
        }
        Request request;
        if (separator == std::string::npos || separator > kMaxHeaders ||
            !parseHeaders(std::string_view(data).substr(0, separator), request)) {
            reply(socket, "400 Bad Request");
            return;
        }

        const std::string portSuffix = ":" + std::to_string(port);
        const auto host = request.header("host");
        if (request.headers.contains("origin") ||
            (host != "127.0.0.1" + portSuffix && host != "localhost" + portSuffix)) {
            reply(socket, "403 Forbidden");
        } else if (request.path != "/mcp") {
            reply(socket, "404 Not Found");
        } else if (request.method != "POST") {
            reply(socket, "405 Method Not Allowed", {}, "Allow: POST\r\n");
        } else if (request.headers.contains("transfer-encoding") ||
                   request.headers.contains("expect") ||
                   (request.headers.contains("mcp-protocol-version") &&
                    !supportedVersion(request.header("mcp-protocol-version")))) {
            reply(socket, "400 Bad Request");
        } else {
            const auto length = request.header("content-length");
            size_t count = 0;
            if (length.empty()) {
                reply(socket, "411 Length Required");
                return;
            }
            const auto end = length.data() + length.size();
            const auto parsed = std::from_chars(length.data(), end, count);
            if (parsed.ec != std::errc{} || parsed.ptr != end || count > kMaxBody) {
                reply(socket, "400 Bad Request");
                return;
            }
            const auto type = request.header("content-type");
            if (type.substr(0, type.find(';')) != "application/json") {
                reply(socket, "415 Unsupported Media Type");
                return;
            }
            data.erase(0, separator + 4);
            while (data.size() < count && receive(socket, data, deadline)) {}
            if (data.size() != count) {
                reply(socket, "400 Bad Request");
                return;
            }
            handleRpc(socket, data);
        }
    }

    void run() {
        while (!stopping) {
            if (!ready(listener, false, Clock::now() + 50ms)) continue;
            const SOCKET client = accept(listener, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            if (SetHandleInformation(reinterpret_cast<HANDLE>(client), HANDLE_FLAG_INHERIT, 0) &&
                nonblocking(client))
                serve(client);
            closesocket(client);
        }
    }
};

McpServer::McpServer() = default;
McpServer::~McpServer() = default;

bool McpServer::start(int port, std::function<bool()> wake, std::wstring& error) {
    if (impl_ || port < 1 || port > 65535) return false;
    auto impl = std::make_unique<Impl>();
    WSADATA data{};
    const int startup = WSAStartup(MAKEWORD(2, 2), &data);
    if (startup != 0) {
        error = L"Could not initialize Winsock (" + std::to_wstring(startup) + L").";
        return false;
    }
    impl->networkStarted = true;
    impl->listener = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                               WSA_FLAG_NO_HANDLE_INHERIT);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<u_short>(port));
    const BOOL exclusive = TRUE;
    if (impl->listener == INVALID_SOCKET ||
        setsockopt(impl->listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) != 0 ||
        !nonblocking(impl->listener) ||
        bind(impl->listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        listen(impl->listener, SOMAXCONN) != 0) {
        error = L"Could not listen on 127.0.0.1:" + std::to_wstring(port) +
            L" (Winsock error " + std::to_wstring(WSAGetLastError()) + L").";
        return false;
    }

    impl->port = port;
    impl->wake = std::move(wake);
    try {
        impl->worker = std::thread([server = impl.get()] { server->run(); });
    } catch (const std::system_error&) {
        error = L"Could not start the MCP server thread.";
        return false;
    }
    impl_ = std::move(impl);
    return true;
}

int McpServer::port() const { return impl_->port; }

void McpServer::drainToolCall(const std::function<McpToolReply(
    const std::string&, const Json&)>& call) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->pending && !impl_->pending->result) {
        impl_->pending->result = call(impl_->pending->name, impl_->pending->arguments);
        impl_->changed.notify_one();
    }
}

} // namespace liney
