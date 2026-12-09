#pragma once

#include <functional>
#include <future>
#include <memory>
#include <string>
#include <variant>

#include "util/Json.h"

namespace liney {

struct McpToolResult {
    std::string text;
    bool error = false;
};

using McpToolReply = std::variant<McpToolResult, std::future<McpToolResult>>;

// One loopback listener per window. Socket handling stays on the worker;
// drainToolCall runs the pending request on the window thread.
class McpServer {
public:
    McpServer();
    ~McpServer();

    bool start(int port, std::function<bool()> wake, std::wstring& error);
    int port() const;
    void drainToolCall(const std::function<McpToolReply(
        const std::string&, const Json&)>& call);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace liney
