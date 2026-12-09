#include "app/Window.h"
#include "app/WindowInternal.h"
#include "app/McpDialogResource.h"

#include <commctrl.h>

#include "core/McpServer.h"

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
        L"\n\nLocal MCP clients can read and type in the selected shell pane.";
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
    mcpServer_->drainToolCall([this](const std::string& name, const Json& args) -> McpToolResult {
        if (!IsWindowVisible(hwnd_))
            return {"Show the Liney window to resume MCP access.", true};
        if (!IsWindowEnabled(hwnd_))
            return {"Close the open Liney dialog to resume MCP access.", true};
        TerminalSession* session = activeSession();
        if (!session || session->isSerial())
            return {"Select a local or SSH shell pane in Liney.", true};
        if (session->exited())
            return {"The selected shell has closed. Reconnect or select another shell.", true};
        if (!session->canShareShell())
            return {session->isSsh()
                ? "The selected SSH shell is connecting. Finish SSH authentication in Liney."
                : "The selected shell is starting. Try again when it is ready.", true};
        const std::string id = std::to_string(session->id());
        if (name == "terminal_get_active") {
            Json active = Json::object();
            active.set("terminalId", Json::str(id));
            active.set("title", Json::str(wideToUtf8(session->title())));
            return {active.dump(0)};
        }
        if (args["terminalId"].asString() != id)
            return {"The selected terminal changed. Call terminal_get_active again.", true};
        if (name == "terminal_send_input") {
            const std::string input = args["text"].asString();
            if (input.empty() || input.size() > 4096 ||
                input.find('\0') != std::string::npos || utf8ToWide(input).empty())
                return {"Enter between 1 and 4096 bytes of UTF-8 terminal input.", true};
            if (!session->sendSharedInput(input)) return {"The terminal could not accept input.", true};
            session->scrollToBottom();
            showToast(L"MCP sent input to the selected terminal.");
            return {"Input sent."};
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
        return {std::move(screen)};
    });
}

} // namespace liney
