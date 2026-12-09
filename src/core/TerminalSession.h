#pragma once

#include <cstdint>
#include <chrono>
#include <memory>
#include <string>
#include <optional>
#include <vector>
#include <utility>

#include "pty/ConPty.h"
#include "serial/SerialPort.h"
#include "core/SerialProfiles.h"
#include "core/SshConnection.h"
#include "core/SshProfiles.h"
#include "render/Cell.h"
#include "vt/Notification.h"
#include "vt/Terminal.h"

namespace liney {

enum class CommandState { Running, Succeeded, Failed };

struct CommandBlock {
    uint64_t id = 0;
    std::wstring command;
    std::wstring cwd;
    CommandState state = CommandState::Running;
    int exitCode = 0;
    std::chrono::steady_clock::time_point startedAt;
    std::chrono::milliseconds duration{0};
    uint64_t startRow = 0;
    uint64_t endRow = 0;
    bool bookmarked = false;
};

enum class SessionRole { Shell, Ssh, Serial, Agent };
enum class AgentActivity { Idle, Running, Waiting, NeedsInput, Done, Failed };

struct SessionContext {
    SessionRole role = SessionRole::Shell;
    // True when the session intentionally belongs to a workspace project or
    // worktree. False is also persisted for generic tabs so restoring a tab
    // whose cwd happens to be inside a project does not assign project history
    // to it later.
    bool workspaceScoped = false;
    std::wstring projectPath;
    std::wstring worktreePath;
    std::wstring taskName;
    std::wstring agentName;
    std::wstring testCommand;
    // Set for SSH sessions opened from the saved SSH sidebar. The FILES panel
    // uses the saved profile to make a remote directory request on the live
    // SSH connection (SFTP, with a sudo-backed root fallback when available).
    std::optional<SshProfile> sshProfile;
};

struct InlineImage {
    std::wstring path;       // private temporary file, decoded from OSC 1337
    uint64_t row = 0;        // absolute terminal row
    uint16_t column = 0;
    uint16_t widthCells = 20;
    uint16_t heightCells = 10;
};

// One terminal: a shell (ConPTY) feeding a terminal core (Terminal) whose
// screen is snapshotted into a Grid for rendering. This is the unit a pane
// hosts; tabs/splits compose many of these.
//
// Not movable/copyable (owns reader threads and mutexes); always heap-owned via
// unique_ptr. terminal_ is declared before both transports so their reader
// threads, which call terminal_.write, are joined before terminal_ is
// destroyed.
class TerminalSession {
public:
    TerminalSession();
    ~TerminalSession();

    TerminalSession(const TerminalSession&) = delete;
    TerminalSession& operator=(const TerminalSession&) = delete;

    // Start the shell in `cwd` (empty = inherit) at the given cell size.
    // `scrollback` is the max number of history lines to retain.
    bool start(const std::wstring& shell, const std::wstring& cwd, int cols,
               int rows, int scrollback = 10000);

    // Open a Windows COM port and feed its byte stream through the same VT
    // parser/grid used by ConPTY shells. `scrollback` has the same meaning as
    // start(). The profile is retained so the parent can persist/reopen it.
    bool startSerial(const SerialProfile& profile, int cols, int rows,
                     int scrollback = 10000);

    // Start an embedded SSH shell. The SSH transport owns one authenticated
    // session containing both the interactive shell and the future SFTP
    // subsystem; local shells continue to use ConPTY.
    bool startSsh(const SshProfile& profile, int cols, int rows,
                  int scrollback = 10000,
                  const SshCredentials& credentials = {});

    void sendBytes(const char* data, size_t len);
    uint64_t id() const { return id_; }
    bool canShareShell() const {
        return active_ && !isSerial() && !exited() && (!ssh_ || ssh_->isConnected());
    }
    bool sendSharedInput(const std::string& text);
    void resize(int cols, int rows, int cellWidthPx, int cellHeightPx);
    void setTheme(const Theme& theme) { terminal_.setTheme(theme); }

    // Refresh the renderable snapshot into the session's grid.
    void snapshot();
    const Grid& grid() const { return grid_; }
    Grid& grid() { return grid_; }  // UI stamps selection onto it before drawing
    const std::vector<InlineImage>& inlineImages() const { return inlineImages_; }

    // Scroll the viewport over scrollback history.
    void scrollViewport(int deltaLines) { terminal_.scrollViewport(deltaLines); }
    void scrollToBottom() { terminal_.scrollToBottom(); }

    // Terminal modes the UI keys off (queried from the core).
    bool bracketedPaste() { return terminal_.bracketedPaste(); }
    bool applicationCursorKeys() { return terminal_.applicationCursorKeys(); }
    bool altScreenActive() { return terminal_.altScreenActive(); }
    std::wstring hyperlinkAt(int vx, int vy) { return terminal_.hyperlinkAt(vx, vy); }

    // Selection (terminal-owned; viewport cell coordinates).
    void selectionBegin(int vx, int vy) { terminal_.selectionBegin(vx, vy); }
    bool selectionDragTo(int vx, int vy) { return terminal_.selectionDragTo(vx, vy); }
    void selectionWord(int vx, int vy) { terminal_.selectionWord(vx, vy); }
    void selectionLine(int vx, int vy) { terminal_.selectionLine(vx, vy); }
    void selectionAll() { terminal_.selectionAll(); }
    void selectionClear() { terminal_.selectionClear(); }
    bool hasSelection() { return terminal_.hasSelection(); }
    std::string selectionUtf8() { return terminal_.selectionUtf8(); }

    // Scrollback-wide find support.
    bool dumpBufferUtf8(std::string& out) { return terminal_.dumpBufferUtf8(out); }
    uint64_t viewportRow() { return terminal_.viewportRow(); }
    void scrollToRow(uint64_t row) { terminal_.scrollToRow(row); }

    // Mouse reporting (see Terminal::encodeMouse for the parameters).
    bool mouseTracking() { return terminal_.mouseTracking(); }
    std::string encodeMouse(int action, int button, float px, float py,
                            bool shift, bool ctrl, bool alt, bool anyButtonDown,
                            unsigned cellW, unsigned cellH, unsigned screenW,
                            unsigned screenH) {
        return terminal_.encodeMouse(action, button, px, py, shift, ctrl, alt,
                                     anyButtonDown, cellW, cellH, screenW,
                                     screenH);
    }

    bool exited() const {
        if (isSsh()) return ssh_->hasExited();
        return isSerial() ? serial_.hasExited() : pty_.hasExited();
    }
    // True while the shell is running a command (has a child process), so the
    // UI can warn before closing a tab/pane that's doing work.
    bool hasRunningChild() const {
        if (isSsh()) return false;
        return isSerial() ? serial_.hasRunningChild() : pty_.hasRunningChild();
    }
    unsigned long shellPid() const {
        if (isSsh()) return 0;
        return isSerial() ? serial_.processId() : pty_.processId();
    }
    bool isSsh() const { return ssh_ != nullptr; }
    bool isSerial() const { return serialProfile_.has_value(); }
    bool serialRawTextMode() const {
        return isSerial() && serialProfile_->mode == SerialMode::RawText;
    }
    bool serialRawMode() const {
        return isSerial() && serialProfile_->mode == SerialMode::RawHexMonitor;
    }
    const SerialProfile* serialProfile() const {
        return serialProfile_ ? &*serialProfile_ : nullptr;
    }
    // Queue a typed directory listing on the same authenticated SSH session.
    // The request and result APIs are intentionally transport-neutral for the
    // FILES panel; neither method calls libssh2 on the UI thread.
    SshDirectoryRequestId requestSftpDirectory(
        const std::wstring& path, std::size_t maximumEntries = 500);
    std::optional<SshDirectoryListing> takeSftpDirectoryResult(
        SshDirectoryRequestId requestId);
    SshFileOperationRequestId requestSftpFileOperation(
        SshFileOperationKind kind, const std::wstring& source,
        const std::wstring& destination = L"");
    std::optional<SshFileOperationResult> takeSftpFileOperationResult(
        SshFileOperationRequestId requestId);
    bool requestDirectSftpDirectory(const std::wstring& path,
        std::function<void(SshDirectoryListing)> complete) {
        return ssh_ && ssh_->requestDirectDirectory(path, std::move(complete));
    }
    bool requestDirectSftpFile(SshDirectFileRequest request,
        std::function<void(SshFileOperationResult)> complete) {
        return ssh_ && ssh_->requestDirectFile(std::move(request), std::move(complete));
    }
    DWORD serialErrorCode() const { return serial_.errorCode(); }
    std::wstring serialErrorMessage() const { return serial_.errorMessage(); }
    // Parse and send exact byte pairs such as "7e 00 ff". This is available
    // in both serial display modes so a parent dialog can offer a hex action.
    bool sendSerialHexInput(const std::wstring& input,
                            std::wstring* error = nullptr);
    // Raw-text serial mode keeps a local line editor. Printable input is shown
    // immediately, but only submit sends it to the device.
    void appendSerialText(const wchar_t* text, size_t len);
    void backspaceSerialText();
    void submitSerialText();
    void clearSerialText();
    AgentActivity agentActivity() const;
    const std::wstring& cwd() const { return cwd_; }
    const std::wstring& title() const { return title_; }
    const std::wstring& shellCommand() const { return shell_; }
    // Keep the unprepared command for layout persistence and restart. The
    // running PTY may contain Liney's PowerShell bootstrap arguments.
    void setShellCommandForPersistence(std::wstring command) {
        shell_ = std::move(command);
    }
    const SessionContext& context() const { return context_; }
    void setContext(SessionContext context) { context_ = std::move(context); }
    const std::vector<CommandBlock>& commandBlocks() const { return commandBlocks_; }
    bool hasPendingClipboardRequest() const { return !clipboardRequest_.empty(); }
    std::string takeClipboardRequest();
    std::string commandOutputUtf8(size_t index);
    bool jumpPreviousCommand();
    bool jumpNextCommand();
    void toggleBookmarkLastCommand();

    // Pull OSC-driven updates: refresh title/cwd and append any notifications.
    // Called every frame for every session (so background panes notify too).
    void poll(std::vector<Notification>& notes) {
        std::wstring c;
        if (terminal_.takeCwd(c) && !c.empty()) cwd_ = c;
        std::wstring t = terminal_.oscTitle();
        if (!t.empty()) title_ = prettifyTitle(t);
        terminal_.drainNotifications(notes);
        processSemanticEvents();
    }

private:
    const uint64_t id_;

    // Shells report their own exe path as the console title
    // ("C:\WINDOWS\SYSTEM32\cmd.exe", or "…cmd.exe - <command>" while a
    // command runs). Turn that into something a human wants on a tab: the
    // running command, or the current directory's name.
    std::wstring prettifyTitle(const std::wstring& t) const;
    void processSemanticEvents();
    void capturePromptInput(const char* data, size_t len);

    Terminal terminal_;
    ConPty pty_;
    SerialPort serial_;
    std::unique_ptr<SshConnection> ssh_;
    Grid grid_;
    std::wstring cwd_;
    std::wstring title_;
    std::wstring shell_;
    int cols_ = 0, rows_ = 0;
    int cellW_ = 0, cellH_ = 0;
    bool active_ = false;
    bool atPrompt_ = false;
    uint64_t nextCommandId_ = 1;
    std::string promptInputUtf8_;
    bool promptEscape_ = false;
    std::chrono::steady_clock::time_point pendingCommandStartedAt_{};
    uint64_t pendingCommandRow_ = 0;
    std::vector<CommandBlock> commandBlocks_;
    size_t commandNavigation_ = 0;
    std::string clipboardRequest_;
    std::vector<InlineImage> inlineImages_;
    SessionContext context_;
    std::optional<SerialProfile> serialProfile_;
    std::wstring serialTextLine_;
    uint64_t rawSerialOffset_ = 0;
    AgentActivity reportedAgentActivity_ = AgentActivity::Idle;
};

} // namespace liney
