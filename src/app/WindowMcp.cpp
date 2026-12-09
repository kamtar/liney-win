#include "app/Window.h"
#include "app/WindowInternal.h"
#include "app/McpDialogResource.h"

#include <commctrl.h>
#include <wincrypt.h>

#include <cmath>

#include "core/McpServer.h"
#include "util/Base64.h"

namespace liney {
namespace {

INT_PTR CALLBACK portDialogProc(HWND dialog, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_INITDIALOG) {
        SetDlgItemInt(dialog, IDC_MCP_PORT, static_cast<UINT>(lParam), FALSE);
        HWND edit = GetDlgItem(dialog, IDC_MCP_PORT);
        SetFocus(edit);
        SendMessageW(edit, EM_SETSEL, 0, -1);
        return FALSE;
    }
    if (msg != WM_COMMAND) return FALSE;
    switch (LOWORD(wParam)) {
    case IDOK: {
        HWND edit = GetDlgItem(dialog, IDC_MCP_PORT);
        wchar_t value[6]{};
        const int length = GetWindowTextLengthW(edit);
        int port = 0;
        if (length <= 0 || length >= _countof(value) ||
            GetWindowTextW(edit, value, _countof(value)) != length ||
            !parseSshPort(value, port)) {
            MessageBoxW(dialog, L"Enter a port from 1 to 65535.", L"Local MCP server",
                        MB_OK | MB_ICONWARNING);
            SetFocus(edit);
            SendMessageW(edit, EM_SETSEL, 0, -1);
            return TRUE;
        }
        EndDialog(dialog, port);
        return TRUE;
    }
    case IDCANCEL:
        EndDialog(dialog, 0);
        return TRUE;
    default:
        return FALSE;
    }
}

std::wstring sftpPath(const Json& value) {
    const std::string path = value.asString();
    if (path.size() > 4096 || path.find('\0') != std::string::npos) return {};
    return utf8ToWide(path);
}

McpToolResult encodeSftpRead(const SshFileOperationResult& result, uint64_t offset) {
    std::string encoded;
    if (!result.data.empty()) {
        const auto* bytes = reinterpret_cast<const BYTE*>(result.data.data());
        const auto count = static_cast<DWORD>(result.data.size());
        constexpr DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
        DWORD length = 0;
        if (!CryptBinaryToStringA(bytes, count, flags, nullptr, &length))
            return {"Could not encode remote file data.", true};
        encoded.resize(length);
        if (!CryptBinaryToStringA(bytes, count, flags, encoded.data(), &length))
            return {"Could not encode remote file data.", true};
        encoded.resize(length);
    }
    Json read = Json::object();
    read.set("dataBase64", Json::str(std::move(encoded)));
    read.set("nextOffset", Json::number(static_cast<double>(offset + result.data.size())));
    read.set("eof", Json::boolean(result.eof));
    return {read.dump(0)};
}

McpToolReply startSftpTool(TerminalSession& pane, const std::string& name, const Json& args) {
    if (!pane.isSsh()) return McpToolResult{"Select an authenticated SSH shell for SFTP.", true};
    auto path = sftpPath(args["path"]);
    if (path.empty()) return McpToolResult{"Enter a valid UTF-8 remote path.", true};

    auto promise = std::make_shared<std::promise<McpToolResult>>();
    auto future = promise->get_future();
    bool started = false;
    if (name == "sftp_list") {
        started = pane.requestDirectSftpDirectory(path, [promise](SshDirectoryListing result) {
            if (!result.ok) {
                promise->set_value({wideToUtf8(result.error), true});
                return;
            }
            Json listing = Json::object();
            listing.set("path", Json::str(wideToUtf8(result.path)));
            listing.set("limitReached", Json::boolean(result.entries.size() >= kSftpListEntries));
            Json entries = Json::array();
            for (const auto& entry : result.entries) {
                Json item = Json::object();
                item.set("name", Json::str(wideToUtf8(entry.name)));
                item.set("isDirectory", Json::boolean(entry.isDirectory));
                item.set("sizeBytes", Json::str(std::to_string(entry.size)));
                entries.push(std::move(item));
            }
            listing.set("entries", std::move(entries));
            promise->set_value({listing.dump(0)});
        });
    } else {
        SshDirectFileRequest request;
        request.path = std::move(path);
        if (name == "sftp_read_file") {
            const double offset = args.contains("offset") ? args["offset"].asNumber(-1) : 0;
            if (!std::isfinite(offset) || offset < 0 ||
                offset > 9007199254708223.0 || std::floor(offset) != offset)
                return McpToolResult{"Enter a valid nonnegative file offset.", true};
            request.offset = static_cast<uint64_t>(offset);
        } else if (name == "sftp_create_file") {
            request.kind = SshFileOperationKind::Create;
            const Json& data = args["dataBase64"];
            if (data.type() != Json::Type::String ||
                !decodeBase64(data.asString(), request.data, kSftpTransferBytes))
                return McpToolResult{"Supply valid base64 for up to 32 KiB of file data.", true};
        } else {
            request.kind = SshFileOperationKind::Rename;
            request.destination = sftpPath(args["destination"]);
            if (request.destination.empty())
                return McpToolResult{"Enter a valid UTF-8 destination path.", true};
        }
        const auto offset = request.offset;
        const auto kind = request.kind;
        started = pane.requestDirectSftpFile(std::move(request),
            [promise, offset, kind](SshFileOperationResult result) {
                if (!result.ok)
                    promise->set_value({wideToUtf8(result.error), true});
                else if (kind == SshFileOperationKind::Read)
                    promise->set_value(encodeSftpRead(result, offset));
                else
                    promise->set_value({kind == SshFileOperationKind::Create
                        ? "Remote file created." : "Remote path renamed."});
            });
    }
    if (!started) return McpToolResult{"The SSH connection is busy or closed. Try again shortly.", true};
    return McpToolReply{std::move(future)};
}

} // namespace

void Window::openMcpDialog() {
    if (!mcpServer_) {
        const auto chosen = DialogBoxParamW(GetModuleHandleW(nullptr),
            MAKEINTRESOURCEW(IDD_MCP_PORT), hwnd_, portDialogProc, mcpPort_);
        if (chosen <= 0) {
            if (chosen == -1) showToast(L"Could not open the MCP controls.", true);
            return;
        }
        const int port = static_cast<int>(chosen);
        auto server = std::make_unique<McpServer>();
        std::wstring error;
        if (!server->start(port, [window = hwnd_] {
                return PostMessageW(window, kMcpToolCallMessage, 0, 0) != FALSE;
            }, error)) {
            MessageBoxW(hwnd_, error.c_str(), L"Local MCP server", MB_OK | MB_ICONERROR);
            return;
        }
        mcpServer_ = std::move(server);
        mcpPort_ = port;
        updateTitle();
    }

    constexpr int copyAddress = 100;
    constexpr int disable = 101;
    const std::string url = "http://127.0.0.1:" + std::to_string(mcpServer_->port()) + "/mcp";
    const std::wstring address = utf8ToWide(url);
    const std::wstring details = address +
        L"\n\nLocal MCP clients can read and type in the selected shell pane "
        L"and use SFTP in an SSH pane.";
    const TASKDIALOG_BUTTON buttons[] = {
        {copyAddress, L"Copy address"},
        {disable, L"Disable server"},
    };
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize = sizeof(dialog);
    dialog.hwndParent = hwnd_;
    dialog.dwFlags = TDF_POSITION_RELATIVE_TO_WINDOW | TDF_ALLOW_DIALOG_CANCELLATION;
    dialog.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    dialog.pszWindowTitle = L"Local MCP server";
    dialog.pszMainInstruction = L"Local MCP server is enabled";
    dialog.pszContent = details.c_str();
    dialog.cButtons = _countof(buttons);
    dialog.pButtons = buttons;
    dialog.nDefaultButton = IDCLOSE;
    dialog.cxWidth = 224;
    int action = 0;
    if (FAILED(TaskDialogIndirect(&dialog, &action, nullptr, nullptr))) {
        mcpServer_.reset();
        updateTitle();
        showToast(L"Could not open the MCP controls.", true);
        return;
    }
    switch (action) {
    case copyAddress:
        setClipboardText(address);
        break;
    case disable:
        mcpServer_.reset();
        updateTitle();
        showToast(L"Local MCP server disabled.");
        break;
    }
}

void Window::drainMcpToolCall() {
    if (!mcpServer_) return;
    mcpServer_->drainToolCall([this](const std::string& name, const Json& args) -> McpToolReply {
        if (!IsWindowVisible(hwnd_))
            return McpToolResult{"Show the Liney window to resume MCP access.", true};
        if (!IsWindowEnabled(hwnd_))
            return McpToolResult{"Close the open Liney dialog to resume MCP access.", true};
        TerminalSession* session = activeSession();
        if (!session || session->isSerial())
            return McpToolResult{"Select a local or SSH shell pane in Liney.", true};
        if (session->exited())
            return McpToolResult{"The selected shell has closed. Reconnect or select another shell.", true};
        if (!session->canShareShell())
            return McpToolResult{session->isSsh()
                ? "The selected SSH shell is connecting. Finish SSH authentication in Liney."
                : "The selected shell is starting. Try again when it is ready.", true};
        const std::string id = std::to_string(session->id());
        if (name == "terminal_get_active") {
            Json active = Json::object();
            active.set("terminalId", Json::str(id));
            active.set("title", Json::str(wideToUtf8(session->title())));
            active.set("sftp", Json::boolean(session->isSsh()));
            return McpToolResult{active.dump(0)};
        }
        if (args["terminalId"].asString() != id)
            return McpToolResult{"The selected terminal changed. Call terminal_get_active again.", true};
        if (name.starts_with("sftp_")) {
            auto reply = startSftpTool(*session, name, args);
            if (std::holds_alternative<std::future<McpToolResult>>(reply) &&
                (name == "sftp_create_file" || name == "sftp_rename"))
                showToast(L"MCP requested a remote file change over SFTP.");
            return reply;
        }
        if (name == "terminal_send_input") {
            const std::string input = args["text"].asString();
            if (input.empty() || input.size() > 4096 ||
                input.find('\0') != std::string::npos || utf8ToWide(input).empty())
                return McpToolResult{"Enter between 1 and 4096 bytes of UTF-8 terminal input.", true};
            if (!session->sendSharedInput(input))
                return McpToolResult{"The terminal could not accept input.", true};
            session->scrollToBottom();
            showToast(L"MCP sent input to the selected terminal.");
            return McpToolResult{"Input sent."};
        }

        session->snapshot();
        const Grid& grid = session->grid();
        std::string screen;
        for (int row = 0; row < grid.rows; ++row) {
            auto line = rowText(grid, row, nullptr, true);
            const auto last = line.find_last_not_of(L' ');
            line.resize(last == std::wstring::npos ? 0 : last + 1);
            screen += wideToUtf8(line);
            screen += '\n';
        }
        constexpr size_t limit = 64 * 1024;
        if (screen.size() > limit) {
            auto start = screen.size() - limit;
            while ((static_cast<unsigned char>(screen[start]) & 0xC0) == 0x80) ++start;
            screen.replace(0, start, "[Earlier screen text omitted]\n");
        }
        return McpToolResult{std::move(screen)};
    });
}

} // namespace liney
