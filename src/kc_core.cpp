//Copyright(C) 2026 Lost Empire Entertainment
//This program comes with ABSOLUTELY NO WARRANTY.
//This is free software, and you are welcome to redistribute it under certain conditions.
//Read LICENSE.md for more information.

#include "kc_core.hpp"

#if defined(KWIN_ANY)
#include <windows.h>
#include <conio.h>
#include <io.h>
#else
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>
#include <termios.h>
#include <csignal>
#include <cstdio>
#include <cerrno>
#include <linux/limits.h>
#endif

#include "log_utils.hpp"
#include "math_utils.hpp"
#include "string_utils.hpp"

#include <fcntl.h>
#include <clocale>
#include <iostream>
#include <chrono>
#include <mutex>
#include <thread>
#include <atomic>
#include <sstream>

using KalaHeaders::KalaLog::Log;
using KalaHeaders::KalaLog::LogType;
using KalaHeaders::KalaLog::TimeFormat;
using KalaHeaders::KalaLog::DateFormat;

using KalaHeaders::KalaMath::vec2;

using KalaHeaders::KalaString::IsStringInRange;

using KalaCLI::MAX_PAGE_LINES;
using KalaCLI::MAX_TYPED_TEXT_HISTORY;
using KalaCLI::COMMAND_PREFIX;
using KalaCLI::KalaCLICore;
using KalaCLI::Command;
using KalaCLI::CommandPrintType;
using KalaCLI::PageDirection;

#ifdef __linux__
using std::raise;
#endif

using std::string;
using std::string_view;
using std::to_string;
using std::vector;
using std::array;
using std::pair;
using std::min;
using std::max;
using std::clamp;
using std::cout;
using std::cerr;
using std::atexit;
using std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::mutex;
using std::thread;
using std::lock_guard;
using std::atomic;
using std::function;
using std::ostringstream;
using std::filesystem::path;

static constexpr u32 MAX_COMMAND_PARAM_LENGTH = 20;
static constexpr u32 PAGE_TITLE_MAX_WIDTH = 50;
static constexpr u32 WIDTH_MIN = 40;
static constexpr u32 HEIGHT_MIN = 15;

static bool isVerboseLoggingEnabled{};
static path exePath{};

static CommandPrintType commandPrintType{};
 
struct CoreData
{
	atomic<bool> startedUpdate{};
    atomic<bool> startedCommand{};

    vec2 lastSize{};

	ostringstream frame{};
	bool hasReservedFrame{};

	bool inPageMode{};

    bool isResizeDirty = true;
    bool isInputDirty = true;
    bool isUserTextUpdateDirty = true;

	u32 cursorPos{};
	u32 innerW{};

	int real_out = -1;
	int real_err = -1;
	int cap_pipe[2] = { -1, -1 };
	mutex externalMutex{};

#ifdef KWIN_ANY
	DWORD g_origInMode{};
	DWORD g_origOutMode{};
	UINT g_origOutCP{};
	UINT g_origInCP{};
#else
	struct termios orig_term{};
#endif
};

struct OverwrittenRow
{
    string content{};
    u32 row{};
    PageDirection direction{};
};

struct PageViewBoxData
{
	atomic<bool> canConsoleWriteToPage{};
    bool isWrapped{};
    bool hasAppendedConsoleText{};
    bool hasWrittenCommand{};

	string pageTitle{};

    pair<u32, u32> pageScrollRange{};

	u32 innerPageH{};
	u32 pageTop{}; //absolute row at visible row 0
	u32 pageSelection{}; //absolute selected rendered row

	array<string, MAX_PAGE_LINES> pageContent{};
	u32 pageCount{}; //valid entries
	u32 pageHead{}; //oldest entry index

    //rendered content between pageTop and end of innerPageH
    vector<pair<string, u32>> renderedPageContent{};

    //extra storage for overwritten rows,
    //changes rendered page content
    vector<OverwrittenRow> overwrittenRows{};
};

struct InputBoxData
{
	u32 inputScrollOffset{};

	string typedText{};

	array<string, MAX_TYPED_TEXT_HISTORY> typedTextHistory{};
	u32 typedTextCount{}; //valid entries
	u32 typedTextHead{}; //oldest entry index
	int typedHistoryPos = -1; //-1 = empty history, 0 = oldest, count - 1 = newest 
};

static CoreData coreData{};
static PageViewBoxData pageData{};
static InputBoxData inputData{};

static const string cmdHelp =           string(COMMAND_PREFIX) + "help";
static const string cmdClear =          string(COMMAND_PREFIX) + "c";
static const string cmdCommand =        string(COMMAND_PREFIX) + "cmd";
static const string cmdEnableConsole =  string(COMMAND_PREFIX) + "ec";
static const string cmdDisableConsole = string(COMMAND_PREFIX) + "dc";
static const string cmdSetPageTitle =   string(COMMAND_PREFIX) + "spt";
static const string cmdCopyPage =       string(COMMAND_PREFIX) + "cp";
static const string cmdExit =           string(COMMAND_PREFIX) + "e";

static vector<Command> addedCommands{};

static function<void(u32, string)> highlightedRowEnterAction{};
static function<void(string)> prefixlessInputAction{};

enum class ALLOWED_KEY : u32
{
    KEY_BACKSPACE       = 8,
    KEY_DELETE          = 127,
    KEY_CARRIAGE_RETURN = 13, //\r, move cursor to start of line
    KEY_LINE_FEED       = 10, //\n, move cursor down one line
    KEY_TAB             = 9,
    KEY_ARROW_UP        = 1000,
    KEY_ARROW_DOWN      = 1001,
    KEY_ARROW_RIGHT     = 1002,
    KEY_ARROW_LEFT      = 1003
};

static void StartCapture()
{
    if (coreData.real_out != -1) return;

#if defined(KWIN_ANY)
    coreData.real_out = _dup(_fileno(stdout));
    coreData.real_err = _dup(_fileno(stderr));
    _pipe(
        coreData.cap_pipe,
        65536,
        _O_BINARY
        | _O_NOINHERIT);

    _dup2(coreData.cap_pipe[1], _fileno(stdout));
    _dup2(coreData.cap_pipe[1], _fileno(stderr));
    SetStdHandle(STD_OUTPUT_HANDLE, (HANDLE)_get_osfhandle(coreData.cap_pipe[1]));
    SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(coreData.cap_pipe[1]));

    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    cout.setf(std::ios::unitbuf);
    cerr.setf(std::ios::unitbuf);

    thread([]
        {
            static thread_local string carry{};
            char buf[4096]{};

            while (true)
            {
                int n = _read(coreData.cap_pipe[0], buf, sizeof(buf) -1);
                if (n <= 0) continue;

                buf[n] = '\0';
                carry += buf;
                size_t pos{};

                while ((pos = carry.find('\n')) != string::npos)
                {
                    string line = carry.substr(0, pos);
                    carry.erase(0, pos + 1);
                    if (!line.empty()
                        && line.back() == '\r')
                    {
                        line.pop_back();
                    }

                    if (!pageData.canConsoleWriteToPage.load()) continue;

                    KalaCLICore::AppendToPage(std::move(line));
                }

                if (!carry.empty()
                    && pageData.canConsoleWriteToPage.load())
                {
                    string line = carry;
                    if (!line.empty()
                        && line.back() == '\r')
                    {
                        line.pop_back();
                    }
                    KalaCLICore::AppendToPage(std::move(line));
                    carry.clear();
                }
            }
        }).detach();
#else
    coreData.real_out = dup(STDOUT_FILENO);
    coreData.real_err = dup(STDERR_FILENO);
    pipe(coreData.cap_pipe);

    //don't let child keep read end
    fcntl(coreData.cap_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(coreData.cap_pipe[1], F_SETFD, FD_CLOEXEC);
    //make pipe big so big commands dont fill it and freeze
    fcntl(coreData.cap_pipe[1], F_SETPIPE_SZ, 1024 * 1024);

    dup2(coreData.cap_pipe[1], STDOUT_FILENO);
    dup2(coreData.cap_pipe[1], STDERR_FILENO);

    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    cout.setf(std::ios::unitbuf);
    cerr.setf(std::ios::unitbuf);

    thread([]
        {
            static thread_local string carry{};
            char buf[4096]{};

            while (true)
            {
                ssize_t n = read(coreData.cap_pipe[0], buf, sizeof(buf) -1);
                if (n <= 0) continue;

                buf[n] = '\0';
                carry += buf;
                size_t pos{};

                while ((pos = carry.find('\n')) != string::npos)
                {
                    string line = carry.substr(0, pos);
                    carry.erase(0, pos + 1);
                    if (!line.empty()
                        && line.back() == '\r')
                    {
                        line.pop_back();
                    }

                    if (!pageData.canConsoleWriteToPage.load()) continue;

                    KalaCLICore::AppendToPage(std::move(line));
                }

                if (!carry.empty()
                    && pageData.canConsoleWriteToPage.load())
                {
                    string line = carry;
                    if (!line.empty()
                        && line.back() == '\r')
                    {
                        line.pop_back();
                    }
                    KalaCLICore::AppendToPage(std::move(line));
                    carry.clear();
                }
            }
        }).detach();
#endif
}

static u32 GetPushedKey()
{
#if defined(KWIN_ANY)
    if (!_kbhit()) return 0;

    int ch = (u32)_getch();

    //windows extended keys
    if (ch == 0
        || ch == 224)
    {
        int extended = _getch();

        if (extended == 72) return scast<u32>(ALLOWED_KEY::KEY_ARROW_UP);
        if (extended == 80) return scast<u32>(ALLOWED_KEY::KEY_ARROW_DOWN);
        if (extended == 75) return scast<u32>(ALLOWED_KEY::KEY_ARROW_LEFT);
        if (extended == 77) return scast<u32>(ALLOWED_KEY::KEY_ARROW_RIGHT);

        return 0;
    }

    //ANSI escape sequences
    if (ch == 27)
    {
        if (!_kbhit()) return 27;
        if (_getch() != '[') return 0;
        if (!_kbhit()) return 0;

        int ch3 = _getch();
        if (ch3 == 'A') return scast<u32>(ALLOWED_KEY::KEY_ARROW_UP);
        if (ch3 == 'B') return scast<u32>(ALLOWED_KEY::KEY_ARROW_DOWN);
        if (ch3 == 'C') return scast<u32>(ALLOWED_KEY::KEY_ARROW_RIGHT);
        if (ch3 == 'D') return scast<u32>(ALLOWED_KEY::KEY_ARROW_LEFT);

        return 0;
    }

    //allow every printable + allowed key
    if ((ch >= 32
        && ch <= 126)
        || ch == '\n'
        || ch == '\r'
        || ch == 8
        || ch == 127
        || ch == 9)
    {
        return scast<u32>(ch);
    }
    return 0;
#else
    fd_set fds{};

    FD_ZERO(&fds);
    FD_SET(STDIN_FILENO, &fds);
    timeval tv{ 0, 0 };

    if (select(
        STDIN_FILENO + 1,
        &fds,
        nullptr,
        nullptr,
        &tv) <= 0)
    {
        return 0;
    }

    unsigned char c{};
    if (read(
        STDIN_FILENO,
        &c,
        1) != 1)
    {
        return 0;
    }

    //esc sequence
    if (c == 27)
    {
        //peek for [
        unsigned char seq[2]{};

        FD_ZERO(&fds);
        FD_SET(STDIN_FILENO, &fds);
        timeval tv2{ 0, 10000 }; //10ms wait for sequence

        if (select(
            STDIN_FILENO + 1,
            &fds,
            nullptr,
            nullptr,
            &tv2) <= 0)
        {
            return 27;
        }

        if (read(
            STDIN_FILENO,
            &seq[0],
            1) != 1)
        {
            return 27;
        }
        if (seq[0] != '[') return 27; // not an arrow, drain rest

        if (read(
            STDIN_FILENO,
            &seq[1],
            1) != 1)
        {
            return 0;
        }

        if (seq[1] == 'A') return scast<u32>(ALLOWED_KEY::KEY_ARROW_UP);
        if (seq[1] == 'B') return scast<u32>(ALLOWED_KEY::KEY_ARROW_DOWN);
        if (seq[1] == 'C') return scast<u32>(ALLOWED_KEY::KEY_ARROW_RIGHT);
        if (seq[1] == 'D') return scast<u32>(ALLOWED_KEY::KEY_ARROW_LEFT);

        return 0; //other ESC seq, ignore
    }

    if (c > 127) return 0;
    //allow every printable + allowed key
    if ((c >= 32
        && c <= 126)
        || c == '\n'
        || c == '\r'
        || c == 8
        || c == 127
        || c == 9)
    {
        return scast<u32>(c);
    }

    return 0;
#endif
}

namespace KalaCLI
{
    int _ = atexit([]
        {
            if (coreData.startedUpdate.load())
            {
#if defined(KWIN_ANY)
                HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
                HANDLE hOut = (HANDLE)_get_osfhandle(coreData.real_out);
                
                SetConsoleMode(hIn, coreData.g_origInMode);
                SetConsoleMode(hOut, coreData.g_origOutMode);
                SetConsoleOutputCP(coreData.g_origOutCP);
                SetConsoleCP(coreData.g_origInCP);
#else
                tcsetattr(
                    STDIN_FILENO,
                    TCSANOW,
                    &coreData.orig_term);
#endif
            }
        });

    bool KalaCLICore::IsVerboseLoggingEnabled() { return isVerboseLoggingEnabled; }
    void KalaCLICore::SetVerboseLoggingState(bool newValue) { isVerboseLoggingEnabled = newValue; }

	path KalaCLICore::GetExePath()
	{
        if (!exePath.empty()) return exePath;

#if defined(KWIN_ANY)
        wchar_t buffer[MAX_PATH]{};
        DWORD length = GetModuleFileNameW(
            nullptr,
            buffer,
            MAX_PATH);

        if (length > 0
            && length < MAX_PATH)
        {
            exePath = path(buffer);
        }
        else
        {
            ForceClose(
                "KalaCLI core error",
                "Failed to get path to executable!");
        }
#else
        char buffer[PATH_MAX]{};
        ssize_t length = readlink(
            "/proc/self/exe",
            buffer,
            sizeof(buffer) - 1);

        if (length > 0)
        {
            buffer[length] = '\0';
            exePath = path(buffer);
        }
        else
        {
            ForceClose(
                "KalaCLI core error",
                "Failed to get path to executable!");
        }
#endif
        return exePath;
	}

    u32 KalaCLICore::GetRowSize() { return coreData.innerW; }
    u32 KalaCLICore::GetRowCount() { return pageData.innerPageH; }
    u32 KalaCLICore::GetHighlightedRow(TextRange textRange)
    {
        if (!coreData.inPageMode) return 0;

        switch (textRange)
        {
        default:
        case TextRange::ALL:
            return pageData.pageSelection;
        case TextRange::VISIBLE:
            return pageData.pageSelection - pageData.pageTop;
        case TextRange::HIGHLIGHTED_ROW:
            return 0;
        }
    }

    bool KalaCLICore::CanConsoleWriteToPage() { return pageData.canConsoleWriteToPage.load(); }
    void KalaCLICore::SetConsoleWritesToPageState(bool state) { pageData.canConsoleWriteToPage.store(state); }

	CommandPrintType KalaCLICore::GetCommandPrintType() { return commandPrintType; }
	void KalaCLICore::SetCommandPrintType(CommandPrintType newValue)
	{
		commandPrintType = newValue;
		
		string cpt = commandPrintType == CommandPrintType::NONE
			? "none"
			: (commandPrintType == CommandPrintType::COMMANDS
				? "commands"
				: "all");

        if (isVerboseLoggingEnabled)
        {
            AppendToPage("Set command print type to '" + cpt + "'.");
        }
	}

    bool KalaCLICore::GetWrapState() { return pageData.isWrapped; }
    void KalaCLICore::SetWrapState(bool state)
    {
        pageData.isWrapped = state;

        if (isVerboseLoggingEnabled)
        {
            AppendToPage("Set wrapped mode to '" + string(pageData.isWrapped ? "true" : "false") + "'.");
        }

        coreData.isUserTextUpdateDirty = true;
    }

    void KalaCLICore::SetPageScrollRange(pair<u32, u32> range)
    {
        if (range.first + range.second >= pageData.innerPageH)
        {
            AppendToPage(
                "ERROR: Failed to set page scroll range because "
                "top + bottom range cannot be equal to or more than page height!");
            return;
        }

        pageData.pageScrollRange = range;

        if (isVerboseLoggingEnabled)
        {
            AppendToPage(
                "Set page scroll range to '" 
                + to_string(pageData.pageScrollRange.first) + ", " 
                + to_string(pageData.pageScrollRange.second) + "'.");
        }

        coreData.isUserTextUpdateDirty = true;
    }

    void KalaCLICore::SetPageTitle(string_view title)
    {
        if (title.size() < 3)
        {
            AppendToPage("ERROR: Failed to update page title because it was too short!");
            return;
        }

        pageData.pageTitle = title;

        coreData.isUserTextUpdateDirty = true;
    }

    vector<string> KalaCLICore::GetPageContent(TextRange textRange)
    {
        switch (textRange)
        {
        default:
        case TextRange::ALL:
        {
            lock_guard<mutex> lock(coreData.externalMutex);

            vector<string> content{};
            content.reserve(pageData.pageCount);

            for (u32 i = 0; i < pageData.pageCount; ++i)
            {
                content.push_back(pageData.pageContent[
                    (pageData.pageHead + i) % MAX_PAGE_LINES]);
            }

            return content;
        }
        case TextRange::VISIBLE:
        {
            vector<string> content{};
            content.reserve(pageData.renderedPageContent.size());
            for (const pair<string, u32>& row : pageData.renderedPageContent)
            {
                content.push_back(row.first);
            }

            return content;
        }
        case TextRange::HIGHLIGHTED_ROW:
        {
            return
            {
                pageData.renderedPageContent[
                    GetHighlightedRow(TextRange::VISIBLE)].first
            };
        }
        }
    }
    void KalaCLICore::SetPageContent(const vector<string>& content)
    {
        if (pageData.canConsoleWriteToPage.load())
        {
            AppendToPage("ERROR: Failed to update page content because console writing is enabled!");
            return;
        }
        if (content.size() > MAX_PAGE_LINES)
        {
            AppendToPage("ERROR: Failed to update page content because it was too big!");
            return;
        }

        lock_guard<mutex> lock(coreData.externalMutex);

        pageData.pageContent = {};
        pageData.pageHead = 0;
        pageData.pageCount = scast<u32>(content.size());
        pageData.pageTop = 0;
        pageData.pageSelection = 0;

        for (u32 i = 0; i < pageData.pageCount; ++i)
        {
            pageData.pageContent[i] = content[i];
        }

        coreData.isUserTextUpdateDirty = true;
    }
    
    void KalaCLICore::AppendToPage(string_view line)
    {
    		//there was nothing to print...
        if (line.empty()) return;

        if (!coreData.startedUpdate.load())
        {
            Log::Print(line, true);
            return;
        }
        
        static constexpr size_t TAB_WIDTH = 8;

        lock_guard<mutex> lock(coreData.externalMutex);
        
        auto append_row = [&](string_view row) -> void
        	{        
        		if (pageData.pageCount < MAX_PAGE_LINES)
		        {
		            pageData.pageContent[
		            	(pageData.pageHead + pageData.pageCount) 
		            	% MAX_PAGE_LINES] = row;
		            ++pageData.pageCount;
		        }
		        else
		        {
		            pageData.pageContent[pageData.pageHead] = row;
		            pageData.pageHead = 
		            	(pageData.pageHead + 1) % MAX_PAGE_LINES;
		        }
        	};
        
		string row{};
		row.reserve(line.size());
		
		size_t column{};
		
		for (size_t i = 0; i < line.size(); ++i)
		{
			char c = line[i];
			
			//windows-style newline
			if (c == '\r'
				&& i + 1 < line.size()
				&& line[i + 1] == '\n')
			{
				++i;
				c = '\n';
			}
			
			//start a new logical page row
			if (c == '\n')
			{
				append_row(row);
				
				row.clear();
				column = 0;
			}
			//advance to the next tab stop
			else if (c == '\t')
			{
				size_t spaces = TAB_WIDTH - (column % TAB_WIDTH);
				
				row.append(spaces, ' ');
				column += spaces;
			}
			//append regular text
			else
			{
				row += c;
				++column;
			}
		}
		
		//append the final row, including intentional empty rows
		append_row(row);

        if (pageData.canConsoleWriteToPage) pageData.hasAppendedConsoleText = true;

        coreData.isUserTextUpdateDirty = true;
    }

    void KalaCLICore::OverwriteRow(
        const string& content,
        PageDirection pageDirection,
        u32 targetRow)
    {
        if (targetRow >= pageData.innerPageH)
        {
            AppendToPage("ERROR: Target row cannot exceed visible page area height!");
            return;
        }

        lock_guard<mutex> lock(coreData.externalMutex);

        for (auto it = pageData.overwrittenRows.begin();
            it != pageData.overwrittenRows.end();
            ++it)
        {
            if (it->row == targetRow
                && it->direction == pageDirection)
            {
                if (content.empty()) pageData.overwrittenRows.erase(it);
                else                 it->content = content;

                coreData.isUserTextUpdateDirty = true;

                return;
            }
        }

        if (!content.empty())
        {
            pageData.overwrittenRows.push_back(
                {
                    .content = content,
                    .row = targetRow,
                    .direction = pageDirection
                });
        }

        coreData.isUserTextUpdateDirty = true;
    }

    void KalaCLICore::SetHighlightedRowEnterAction(function<void(u32, string)> action)
    {
        if (isVerboseLoggingEnabled) AppendToPage("Updated highlighted enter action.");
        
        highlightedRowEnterAction = action;
    }

    void KalaCLICore::SetPrefixlessInputAction(function<void(string)> action)
    {
        if (isVerboseLoggingEnabled) AppendToPage("Updated prefixless input action.");
        
        prefixlessInputAction = action;
    }

    void KalaCLICore::SendCommand(string_view command)
    {
    	if ((commandPrintType == CommandPrintType::COMMANDS
    		&& command.starts_with(COMMAND_PREFIX))
    		|| commandPrintType == CommandPrintType::ALL)
    	{
    		AppendToPage(command);
    	}
        	
        if (!command.starts_with(COMMAND_PREFIX))
        {
            if (prefixlessInputAction) prefixlessInputAction(string(command));
            return;
        }

        auto split_quotes = [](string_view input) -> vector<string>
            {
                vector<string> result{};
                string current{};
                bool inQuotes{};
                bool hasArgument{};
                
                for (size_t i = 0; i < input.size(); i++)
                {
                    char c = input[i];
                    
                    if (c == '\\')
                    {
                        size_t start = i;
                        
                        while (i + 1 < input.size()
                            && input[i + 1] == '\\')
                        {
                            i++;
                        }
                        
                        size_t count = i - start + 1;
                        
                        if (i + 1 < input.size()
                            && input[i + 1] == '"')
                        {
                            current.append(count / 2, '\\');
                            
                            if (count % 2 != 0) current += '"';
                            else inQuotes = !inQuotes;
                            
                            i++;
                        }
                        else current.append(count, '\\');
                        
                        hasArgument = true;
                    }                    
                    else if (c == '"')
                    {
                        inQuotes = !inQuotes;
                        hasArgument = true;
                    }
                    else if (c == ' '
                        && !inQuotes)
                    {
                        if (hasArgument)
                        {
                            result.push_back(std::move(current));
                            current.clear();
                            hasArgument = false;
                        }
                    }
                    else
                    {
                        current += c;
                        hasArgument = true;
                    }
                }
                
                if (inQuotes) return {};
                if (hasArgument) result.push_back(std::move(current));
                
                return result;
            };
            
        string_view commandName = command.substr(0, command.find(' '));
        
        vector<string> split = commandName == cmdCommand
            ? vector<string>{ string(commandName) }
            : split_quotes(command);
        if (split.empty())
        {
            AppendToPage("ERROR: Quoted command argument was left without ending quote");
            return;
        }
        
        string cmd = split[0];
        string cmdContent{};

        size_t pos = command.find(' ');
        if (pos != string_view::npos)
        {
            cmdContent = string(command.substr(pos + 1));
        }

        if (cmd == cmdHelp)
        {
            if (split.size() > 1)
            {
                AppendToPage("ERROR: Command 'help' does not accept any arguments!");
                return;
            }

            if (!pageData.isWrapped
                && coreData.startedUpdate)
            {
                AppendToPage("WARNING: Wrapping is disabled, help messages may appear clipped!");
            }
            if (!coreData.startedUpdate)
            {
                AppendToPage(
                    "Run the 'help' command again when not in headless mode "
                    "to display additional non-headless commands and interaction info.");
            }

            AppendToPage("Available commands:");
            AppendToPage(cmdHelp + ": lists all available commands and what they do");

            if (coreData.startedUpdate)
            {
                AppendToPage(cmdClear + ": clears all CLI page messages");
                AppendToPage(cmdCommand + " command: sends selected message as command to console");
                AppendToPage(cmdEnableConsole + ": enables console-based updates");
                AppendToPage(cmdDisableConsole + ": disables console-based updates");
                AppendToPage(cmdSetPageTitle + " title: updates page title");
                AppendToPage(cmdCopyPage + ": copies page content to clipboard");
                AppendToPage(cmdExit + ": exit the CLI");
            }

            for (const Command& thisCmd : addedCommands)
            {
                if (!coreData.startedUpdate
                    && !thisCmd.allowInHeadlessMode)
                {
                    continue;
                }

                AppendToPage(string(COMMAND_PREFIX) + thisCmd.primaryParam + ": " + thisCmd.description);
            }

            if (coreData.startedUpdate)
            {
                AppendToPage(" ");
                AppendToPage("How to interact:");
                AppendToPage("Press tab to toggle between page view mode and input mode.");
                AppendToPage(
                    "Page view mode allows you to navigate around the page view box "
                    "which is the big vertically scrollable box above the bottom input box.");
                AppendToPage(
                    "Input mode allows you to navigate around the input box "
                    "which is the short horizontally scrollable box below the page view box.");
                AppendToPage(
                    "Use the up and down keyboard keys to scroll the page view box history, "
                    "use the same keys to scroll the input history.");
                AppendToPage(
                    "Press enter to send a command or message to the cli while in input mode, "
                    "press enter to interact with the highlighted message while in page view mode, "
                    "the default action is to copy it to input box unless it is overwritten.");
            }
        }
        else if (cmd == cmdClear)
        {
            if (!coreData.startedUpdate)
            {
                AppendToPage("ERROR: Command 'c' cannot be called in headless mode!");
                return;
            }
            if (split.size() > 1)
            {
                AppendToPage("ERROR: Command 'c' does not accept any arguments!");
                return;
            }

            lock_guard<mutex> lock(coreData.externalMutex);

            pageData.pageContent = {};
            pageData.pageHead = 0;
            pageData.pageCount = 0;
            pageData.pageTop = 0;
            pageData.pageSelection = 0;
        }
        else if (cmd == cmdCommand)
        {
            if (!coreData.startedUpdate)
            {
                AppendToPage("ERROR: Command 'cmd' cannot be called in headless mode!");
                return;
            }
            if (cmdContent.empty())
            {
                AppendToPage("ERROR: Command 'cmd' requires a command argument!");
                return;
            }
            if (coreData.startedCommand.exchange(true))
            {
                AppendToPage("ERROR: Failed to run command 'cmd' because another command is already running!");
                return;
            }

            AppendToPage("  command: " + cmdContent);

            thread([command = std::move(cmdContent)]()
                {
                    string fullCmd = command + " 2>&1";

#if defined(KWIN_ANY)
                    FILE* fp = _popen(fullCmd.c_str(), "r");
#else
                    FILE* fp = popen(fullCmd.c_str(), "r");
#endif

                    if (!fp)
                    {
                        AppendToPage("ERROR: Failed to run command!");
                    }
                    else
                    {
                        char buf[4096];
                        string carry{};

                        while (fgets(buf, sizeof(buf), fp))
                        {
                            carry += buf;
                            size_t pos{};

                            while ((pos = carry.find('\n')) != string::npos)
                            {
                                string line = carry.substr(0, pos);
                                carry.erase(0, pos + 1);
                                if (!line.empty()
                                    && line.back() == '\r')
                                {
                                    line.pop_back();
                                }

                                AppendToPage(std::move(line));
                            }
                        }

                        if (!carry.empty())
                        {
                            if (carry.back() == '\r') carry.pop_back();
                            AppendToPage(std::move(carry));
                        }

#if defined(KWIN_ANY)
                        _pclose(fp);
#else
                        pclose(fp);
#endif
                    }

                    coreData.startedCommand.store(false);
                }).detach();
        }
        else if (cmd == cmdEnableConsole)
        {
            if (!coreData.startedUpdate)
            {
                AppendToPage("ERROR: Command 'ec' cannot be called in headless mode!");
                return;
            }
            if (split.size() > 1)
            {
                AppendToPage("ERROR: Command 'ec' does not accept any arguments!");
                return;
            }

            if (isVerboseLoggingEnabled) AppendToPage("Enabled console messages.");

            pageData.canConsoleWriteToPage = true;
        }
        else if (cmd == cmdDisableConsole)
        {
            if (!coreData.startedUpdate)
            {
                AppendToPage("ERROR: Command 'dc' cannot be called in headless mode!");
                return;
            }
            if (split.size() > 1)
            {
                AppendToPage("ERROR: Command 'dc' does not accept any arguments!");
                return;
            }

            if (isVerboseLoggingEnabled) AppendToPage("Disabled console messages.");
            
            pageData.canConsoleWriteToPage = false;
        }
        else if (cmd == cmdSetPageTitle)
        {
            if (!coreData.startedUpdate)
            {
                AppendToPage("ERROR: Command 'spt' cannot be called in headless mode!");
                return;
            }
            if (cmdContent.empty())
            {
                AppendToPage("ERROR: Command 'spt' requires a value!");
                return;
            }

            if (isVerboseLoggingEnabled) AppendToPage("Updated page title.");

            SetPageTitle(cmdContent);
        }
        else if (cmd == cmdCopyPage)
        {
            if (!coreData.startedUpdate)
            {
                AppendToPage("ERROR: Command 'cp' cannot be called in headless mode!");
                return;
            }
            if (split.size() > 1)
            {
                AppendToPage("ERROR: Command 'cp' does not accept any arguments!");
                return;
            }

            string combined{};

            {
                lock_guard<mutex> lock(coreData.externalMutex);

                for (size_t i = 0; i < pageData.pageCount; ++i)
                {
                    size_t index = (pageData.pageHead + i) % MAX_PAGE_LINES;
                    combined += pageData.pageContent[index];

                    if (i + 1 < pageData.pageCount)
                    {
#if defined(KWIN_ANY)
                        combined += "\r\n";
#else
                        combined += "\n";
#endif
                    }
                }
            }

            if (combined.empty())
            {
                AppendToPage("ERROR: Failed to copy page content to clipboard because page content was empty!");
                return;
            }

#if defined(KWIN_ANY)
            auto copy_to_clipboard = [&combined]() -> string
                {
                    if (!OpenClipboard(nullptr)) return "Failed to run OpenClipboard.";
                    EmptyClipboard();

                    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, combined.size() + 1);
                    if (!hMem)
                    {
                        CloseClipboard();
                        return "Failed to allocate hMem.";
                    }

                    char* pMem = (char*)GlobalLock(hMem);
                    memcpy(pMem, combined.c_str(), combined.size() + 1);
                    GlobalUnlock(hMem);

                    SetClipboardData(CF_TEXT, hMem);
                    CloseClipboard();

                    return "";
                };

            string err = copy_to_clipboard();
            if (!err.empty())
            {
                AppendToPage("ERROR: Failed to copy page content to clipboard! Reason: " + err);
                return;
            }
#else
            auto copy_to_clipboard = [&combined](bool wl_copy) -> bool
                {
                    FILE* pipe = popen(
                        (wl_copy 
                            ? "wl-copy 2>/dev/null" 
                            : "xclip -selection clipboard 2>/dev/null"),
                            "w");
                    if (!pipe) return false;

                    size_t written = fwrite(
                        combined.data(),
                        1,
                        combined.size(),
                        pipe);

                    return pclose(pipe) == 0
                        && written == combined.size();
                };

            if (!copy_to_clipboard(true)
                && !copy_to_clipboard(false))
            {
                AppendToPage(
                    "ERROR: Failed to copy page content to clipboard because "
                    "'wl-copy' and 'xclip' failed to run!");
                return;
            }
#endif

            if (isVerboseLoggingEnabled) AppendToPage("Copied page content to clipboard.");
        }
        else if (cmd == cmdExit)
        {
            if (!coreData.startedUpdate)
            {
                AppendToPage("ERROR: Command 'e' cannot be called in headless mode!");
                return;
            }
            if (split.size() > 1)
            {
                AppendToPage("ERROR: Command 'e' does not accept any arguments!");
                return;
            }

            exit(0);
        }
        else
        {
            auto call_user_added_command = [&]() -> string
                {
                    for (const Command& thisCmd : addedCommands)
                    {
                        if (string(COMMAND_PREFIX) + thisCmd.primaryParam == cmd)
                        {
                            vector<string> splitCopy = split;
                            splitCopy.erase(splitCopy.begin());

                            if (!thisCmd.allowInHeadlessMode
                                && !coreData.startedUpdate)
                            {
                                return "Command '" + thisCmd.primaryParam + "' cannot be called in headless mode!";
                            }

                            thisCmd.targetFunction(splitCopy);
                            return "";
                        }
                    }

                    return 
                        "Command '" + cmd + "' was not found! "
                        "Type '" + string(COMMAND_PREFIX) + "help' to list all available commands.";
                };

            string err = call_user_added_command();
            if (!err.empty()) AppendToPage("ERROR: " + err);
        }
    }

    void KalaCLICore::AddCommand(Command&& command)
    {
        bool outResult{};
        string err = IsStringInRange(
            command.primaryParam, 
            1, 
            MAX_COMMAND_PARAM_LENGTH,
            outResult);

        if (!err.empty())
        {
            AppendToPage("ERROR: Failed to add command '" + string(command.primaryParam) + "'! Reason: " + err);
            return;
        }
        if (!outResult)
        {
            AppendToPage(
				"ERROR: Failed to add command '" + string(command.primaryParam) 
				+ "' because its parameter length was out of range!");
            return;
        }

        string prefixedParam = string(COMMAND_PREFIX) + command.primaryParam;

        if (prefixedParam == cmdHelp
            || prefixedParam == cmdClear
            || prefixedParam == cmdCommand
            || prefixedParam == cmdEnableConsole
            || prefixedParam == cmdDisableConsole
            || prefixedParam == cmdSetPageTitle
            || prefixedParam == cmdCopyPage
            || prefixedParam == cmdExit)
        {
            AppendToPage(
                "ERROR: Failed to add command because its name '" 
                + string(command.primaryParam) + "' is used by a KalaCLI command!");

            return;
        }

        for (size_t i = 0; i < addedCommands.size(); i++)
        {
			Command& c = addedCommands[i];

            if (command.primaryParam == c.primaryParam)
            {
                AppendToPage("ERROR: Failed to add custom command '" + string(command.primaryParam) + "' because it has already been added!");
                return;
            }
        }

        if (!command.targetFunction)
        {
            AppendToPage(
				"ERROR: Failed to add command '" + string(command.primaryParam) 
				+ "' because it had an empty target function!");
            return;
        }

        if (isVerboseLoggingEnabled)
        {
            AppendToPage("Added new command '" + string(command.primaryParam) + "'!");
        }
        
        addedCommands.push_back(std::move(command));
    }

    void KalaCLICore::UpdateDisplayedContent()
    {
        if (!coreData.startedUpdate.load())
        {
#if defined(KWIN_ANY)
            setlocale(LC_ALL, ".UTF8");

            HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
            HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);

            coreData.g_origOutCP = GetConsoleOutputCP();
            coreData.g_origInCP = GetConsoleCP();
            GetConsoleMode(hIn, &coreData.g_origInMode);
            GetConsoleMode(hOut, &coreData.g_origOutMode);

            SetConsoleOutputCP(CP_UTF8);
            SetConsoleCP(CP_UTF8);

            //input: no line buffering, no echo, window events, vt input
            DWORD newIn = coreData.g_origInMode;
            newIn &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT);
            newIn |= ENABLE_VIRTUAL_TERMINAL_INPUT;
            SetConsoleMode(hIn, newIn);

            //output: enable vt sequences like ESC[24;2H
            DWORD newOut = coreData.g_origOutMode;
            newOut |= ENABLE_VIRTUAL_TERMINAL_PROCESSING
                | ENABLE_PROCESSED_OUTPUT
                | DISABLE_NEWLINE_AUTO_RETURN;
            //disable for better unicode borders
            newOut &= ~ENABLE_LVB_GRID_WORLDWIDE;
            SetConsoleMode(hOut, newOut);
#else
            setlocale(LC_ALL, "");

            tcgetattr(STDIN_FILENO, &coreData.orig_term);
            struct termios raw = coreData.orig_term;
            raw.c_lflag &= ~(ICANON | ECHO); //no line buffering, no kernel echo
            raw.c_cc[VMIN] = 0; //non-blocking read
            raw.c_cc[VTIME] = 0;
            tcsetattr(STDIN_FILENO, TCSANOW, &raw);
#endif

            StartCapture();
            coreData.startedUpdate.store(true);
        }

        auto get_console_size = []() -> vec2
            {
#if defined(KWIN_ANY)
                CONSOLE_SCREEN_BUFFER_INFO csbi{};

                HANDLE hReal = (HANDLE)_get_osfhandle(coreData.real_out);
                if (hReal != INVALID_HANDLE_VALUE
                    && hReal != NULL
                    && GetConsoleScreenBufferInfo(hReal, &csbi))
                {
                    return vec2
                    {
                        scast<f32>(csbi.srWindow.Right - csbi.srWindow.Left + 1),
                        scast<f32>(csbi.srWindow.Bottom - csbi.srWindow.Top + 1)
                    };
                }

                //use conout if stdout was piped
                HANDLE hCon = CreateFileW(
                    L"CONOUT$",
                    GENERIC_READ
                    | GENERIC_WRITE,
                    FILE_SHARE_READ
                    | FILE_SHARE_WRITE,
                    NULL,
                    OPEN_EXISTING,
                    0,
                    NULL);
                if (hCon != INVALID_HANDLE_VALUE)
                {
                    if (GetConsoleScreenBufferInfo(hCon, &csbi))
                    {
                        CloseHandle(hCon);
                        return vec2
                        {
                            scast<f32>(csbi.srWindow.Right - csbi.srWindow.Left + 1),
                            scast<f32>(csbi.srWindow.Bottom - csbi.srWindow.Top + 1)
                        };
                    }
                    CloseHandle(hCon);
                }

                return vec2{ 80.0f, 25.0f };
#else
                struct winsize ws{};
                if (ioctl(coreData.real_out, TIOCGWINSZ, &ws) == 0
                    && ws.ws_col > 0)
                {
                    return vec2
                    {
                        scast<f32>(ws.ws_col),
                        scast<f32>(ws.ws_row)
                    };
                }
                else return vec2{ 80.0f, 25.0f };
#endif
            };

        vec2 totalSize = get_console_size();

        if (coreData.lastSize != totalSize)
        {
            coreData.lastSize = totalSize;
            coreData.isResizeDirty = true;
        }

        auto write_to_console = [](string_view frame) -> bool
            {
#if defined(KWIN_ANY)
                HANDLE handle = (HANDLE)_get_osfhandle(coreData.real_out);
                if (handle == INVALID_HANDLE_VALUE) return false;

                size_t offset{};
                while (offset < frame.size())
                {
                    DWORD written{};
                    DWORD count = scast<DWORD>(min(frame.size() - offset, size_t(1024 * 1024)));

                    if (!WriteFile(
                        handle,
                        frame.data() + offset,
                        count,
                        &written,
                        nullptr))
                    {
                        return false;
                    }

                    if (written == 0) return false;
                    offset += written;
                }
#else
                size_t offset{};
                while (offset < frame.size())
                {
                    ssize_t written = write(
                        coreData.real_out,
                        frame.data() + offset,
                        frame.size() - offset);

                    if (written < 0)
                    {
                        if (errno == EINTR) continue;
                        return false;
                    }

                    if (written == 0) return false;
                    offset += scast<size_t>(written);
                }
#endif
                return true;
            };

        auto clear_screen = []() -> string
            {
#if defined(KWIN_ANY)
                HANDLE handle = (HANDLE)_get_osfhandle(coreData.real_out);

                CONSOLE_SCREEN_BUFFER_INFO csbi{};
                if (!GetConsoleScreenBufferInfo(handle, &csbi))
                {
                    return "GetConsoleScreenBufferInfo failed! Reason: " + to_string(GetLastError());
                }

                DWORD cells = 
                    scast<DWORD>(csbi.dwSize.X)
                    * scast<DWORD>(csbi.dwSize.Y);

                DWORD written{};
                COORD origin{ 0, 0 };

                if (!FillConsoleOutputCharacterW(
                    handle,
                    L' ',
                    cells,
                    origin,
                    &written))
                {
                    return "FillConsoleOutputCharacterW failed! Reason: " + to_string(GetLastError());
                }

                if (!FillConsoleOutputAttribute(
                    handle,
                    csbi.wAttributes,
                    cells,
                    origin,
                    &written))
                {
                    return "FillConsoleOutputAttribute failed! Reason: " + to_string(GetLastError());
                }

                if (!SetConsoleCursorPosition(
                    handle,
                    { 0, 0 }))
                {
                    return "SetConsoleCursorPosition failed! Reason: " + to_string(GetLastError());
                }
#else
                fflush(stdout);

                int capturedOut = dup(STDOUT_FILENO);
                if (capturedOut == -1) return "Captured out returned -1";

                if (dup2(coreData.real_out, STDOUT_FILENO) == -1)
                {
                    close(capturedOut);
                    return "dup2 failed to use 'coreData.real_out'!";
                }

                int result = system("clear");

                bool restored = dup2(capturedOut, STDOUT_FILENO) != -1;
                close(capturedOut);

                if (!restored
                    || result != 0)
                {
                    return "dup2 failed to restore 'capturedOut'!";
                }
#endif
                return "";
            };

        if (totalSize.x < WIDTH_MIN
            || totalSize.y < HEIGHT_MIN)
        {
            string target = 
                (totalSize.x < WIDTH_MIN
                && totalSize.y < HEIGHT_MIN)
                    ? "width and height"
                    : totalSize.x < WIDTH_MIN
                        ? "width"
                        : "height";

            string err = clear_screen();
            if (!err.empty())
            {
                ForceClose(
                    "KalaCLI core error",
                    "Failed to clear console screen! Reason: " + err);
            }

            //write error message
            if (!write_to_console("Cannot draw, console " + target + " is too small!"))
            {
                ForceClose(
                    "KalaCLI core error",
                    "Failed to write to console!");
            }

            return;
        }

        auto count_wrapped_lines = [&](const string& src) -> int
            {
                if (src.empty()
                    || !pageData.isWrapped)
                {
                    return 1;
                }

                int c = 0;
                size_t start = 0;
                while (start < src.size())
                {
                    size_t remaining = src.size() - start;
                    if (remaining <= coreData.innerW)
                    { 
                        c++;
                        break;
                    }

                    size_t searchLimit = start + coreData.innerW;
                    size_t spacePos = src.rfind(' ', searchLimit);
                    if (spacePos != string::npos
                        && spacePos > start
                        && spacePos <= searchLimit)
                    {
                        c++;
                        start = spacePos + 1;
                        while (start < src.size()
                            && src[start] == ' ')
                        {
                            ++start;
                        }
                    }
                    else
                    {
                        //the ... ends the src
                        if ((start + coreData.innerW) < src.size()
                            && coreData.innerW >= 3)
                        {
                            c++;
                            break;
                        }
                        else
                        {
                            c++;
                            start += coreData.innerW;
                        }
                    }
                }
                return c;
            };

        auto handle_input_char = [&](u32 c) -> void
            {
                ALLOWED_KEY key = scast<ALLOWED_KEY>(c);

                if (key == ALLOWED_KEY::KEY_TAB)
                {
                    coreData.inPageMode = !coreData.inPageMode;

                    coreData.isUserTextUpdateDirty = true;

                    return;
                }

                //
                // PAGE READ MODE
                //

                if (coreData.inPageMode)
                {
                    int total{};
                    {
                        lock_guard<mutex> lock(coreData.externalMutex);

                        if (!pageData.isWrapped) total = scast<int>(pageData.pageCount);
                        else
                        {
                            for (u32 i = 0; i < pageData.pageCount; ++i)
                            {
                                total += count_wrapped_lines(pageData.pageContent[
                                    (pageData.pageHead + i) % MAX_PAGE_LINES]);
                            }
                        }
                    }

                    if (key == ALLOWED_KEY::KEY_ARROW_UP
                        && pageData.pageSelection > 0)
                    {
                        pageData.pageSelection--;

                        coreData.isUserTextUpdateDirty = true;
                    }
                    else if (key == ALLOWED_KEY::KEY_ARROW_DOWN
                        && (int)pageData.pageSelection < total - 1)
                    {
                        pageData.pageSelection++;

                        coreData.isUserTextUpdateDirty = true;
                    }
                    else if (key == ALLOWED_KEY::KEY_CARRIAGE_RETURN
                        || key == ALLOWED_KEY::KEY_LINE_FEED)
                    {
                        u32 highlightedRow = GetHighlightedRow(TextRange::VISIBLE);
                        string highlightedtext{};
                        {
                            lock_guard<mutex> lock(coreData.externalMutex);

                            if (highlightedRow < pageData.renderedPageContent.size())
                            {
                                highlightedtext = pageData.renderedPageContent[highlightedRow].first;
                            }
                        }

                        if (!highlightedRowEnterAction)
                        {
                            inputData.typedText = highlightedtext;
                            coreData.cursorPos = inputData.typedText.size();
                            coreData.inPageMode = false;
                        }
                        else
                        {
                            highlightedRowEnterAction(
                                highlightedRow,
                                highlightedtext);
                        }

                        coreData.isUserTextUpdateDirty = true;
                    }

                    return;
                }

                //
                // INPUT MODE 
                //

                //printable character
                if (!coreData.inPageMode
                    && c >= 32
                    && c <= 126)
                {
                    if (inputData.typedText.size() < MAX_INPUT_LENGTH)
                    {
                        inputData.typedText.insert(inputData.typedText.begin() + coreData.cursorPos, c);
                        coreData.cursorPos++;
                        inputData.typedHistoryPos = inputData.typedTextCount > 0
                            ? (int)inputData.typedTextCount - 1
                            : -1;
                    }

                    coreData.isInputDirty = true;

                    return;
                }

                if (key == ALLOWED_KEY::KEY_ARROW_LEFT
                    && coreData.cursorPos > 0)
                {
                    coreData.cursorPos--;

                    coreData.isInputDirty = true;
                }
                else if (key == ALLOWED_KEY::KEY_ARROW_RIGHT
                    && coreData.cursorPos < inputData.typedText.size())
                {
                    coreData.cursorPos++;

                    coreData.isInputDirty = true;
                }
                else if (key == ALLOWED_KEY::KEY_ARROW_UP)
                {
                    if (inputData.typedTextCount == 0) return;

                    if (inputData.typedText.empty()
                        || inputData.typedHistoryPos == -1)
                    {
                        inputData.typedHistoryPos = (int)inputData.typedTextCount - 1;
                    }
                    else
                    {
                        --inputData.typedHistoryPos;
                        if (inputData.typedHistoryPos < 0) inputData.typedHistoryPos = (int)inputData.typedTextCount - 1;
                    }

                    inputData.typedText = inputData.typedTextHistory[
						(inputData.typedTextHead + (u32)inputData.typedHistoryPos) 
						% MAX_TYPED_TEXT_HISTORY];
                    coreData.cursorPos = inputData.typedText.size();

                    coreData.isInputDirty = true;
                }
                else if (key == ALLOWED_KEY::KEY_ARROW_DOWN)
                {
                    if (inputData.typedTextCount == 0) return;

                    if (inputData.typedText.empty()
                        || inputData.typedHistoryPos == -1)
                    {
                        inputData.typedHistoryPos = 0;
                    }
                    else
                    {
                        ++inputData.typedHistoryPos;
                        if (inputData.typedHistoryPos >= (int)inputData.typedTextCount) inputData.typedHistoryPos = 0;
                    }

                    inputData.typedText = inputData.typedTextHistory[
						(inputData.typedTextHead + (u32)inputData.typedHistoryPos) 
						% MAX_TYPED_TEXT_HISTORY];
                    coreData.cursorPos = inputData.typedText.size();

                    coreData.isInputDirty = true;
                }
                else if (key == ALLOWED_KEY::KEY_CARRIAGE_RETURN
                    || key == ALLOWED_KEY::KEY_LINE_FEED)
                {
                    if (!inputData.typedText.empty())
                    {
                        if (inputData.typedTextCount < MAX_TYPED_TEXT_HISTORY)
                        {
                            inputData.typedTextHistory[
								(inputData.typedTextHead + inputData.typedTextCount) 
								% MAX_TYPED_TEXT_HISTORY] = inputData.typedText;
                            ++inputData.typedTextCount;
                        }
                        else
                        {
                            inputData.typedTextHistory[inputData.typedTextHead] = inputData.typedText;
                            inputData.typedTextHead = (inputData.typedTextHead + 1) % MAX_TYPED_TEXT_HISTORY;
                        }

                        SendCommand(inputData.typedText);

                        inputData.typedText.clear();
                        coreData.cursorPos = 0;
                        inputData.inputScrollOffset = 0;
                        inputData.typedHistoryPos = inputData.typedTextCount > 0
                            ? (int)inputData.typedTextCount - 1
                            : -1;

                        coreData.isUserTextUpdateDirty = true;
                        pageData.hasWrittenCommand = true;
                    }
                }
                else if ((key == ALLOWED_KEY::KEY_BACKSPACE
                    || key == ALLOWED_KEY::KEY_DELETE)
                    && coreData.cursorPos > 0
                    && !inputData.typedText.empty())
                {
                    inputData.typedText.erase(coreData.cursorPos - 1, 1);
                    coreData.cursorPos--;
                    inputData.typedHistoryPos = inputData.typedTextCount > 0
                        ? (int)inputData.typedTextCount - 1
                        : -1;

                    coreData.isInputDirty = true;
                }
            };

        while (u32 c = GetPushedKey()) handle_input_char(c);

        if (!coreData.hasReservedFrame)
        {
            coreData.frame.str().reserve(65536);
            coreData.hasReservedFrame = true;
        }

        auto draw_top_border = [](string horizontalBar, u32 w) -> void
            {
                if (pageData.pageTitle.empty()        //no content to draw
                    || pageData.pageTitle.size() < 3) //content is too short
                {
                    coreData.frame << "┌" << horizontalBar << "┐";

                    return;
                }

                u32 available = min(w - 8, PAGE_TITLE_MAX_WIDTH);

                auto get_display = [&]() -> string
                    {
                        static int offset{};
                        static int dir = 1; //1 = right, -1 = left
                        static int pause{};
                        static auto last = steady_clock::now();
                        static string lastTitle{};
                        static u32 lastAvailable{};

                        if (pageData.pageTitle != lastTitle
                            || available != lastAvailable)
                        {
                            lastTitle = pageData.pageTitle;
                            lastAvailable = available;

                            offset = 0;
                            dir = 1;
                            pause = 0;

                            last = steady_clock::now();
                        }

                        if (pageData.pageTitle.size() <= available)
                        {
                            offset = 0;
                            dir = 1;
                            return pageData.pageTitle;
                        }

                        int maxOffset = (int)pageData.pageTitle.size() - (int)available;
                        auto now = steady_clock::now();

                        if (now - last >= milliseconds(250))
                        {
                            last = now;
                            if (pause > 0) pause--;
                            else
                            {
                                offset += dir;
                                if (offset >= maxOffset)
                                {
                                    offset = maxOffset; //far right - loses its ...
                                    dir = -1;
                                    pause = 1; //wait 1 sec
                                }
                                else if (offset <= 0)
                                {
                                    offset = 0; //far left
                                    dir = 1;
                                    pause = 1; //wait 1 sec
                                }
                            }
                        }

                        if (offset < 0) offset = 0;
                        if (offset > maxOffset) offset = maxOffset;

                        //no dots at true left
                        if (offset == 0)
                        {
                            return pageData.pageTitle.substr(0, available - 3) + "...";
                        }
                        //no dots at true right
                        else if (offset == maxOffset)
                        {
                            return "..." + pageData.pageTitle.substr(pageData.pageTitle.size() - (available - 3));
                        }
                        //middle of scroll - dots on both sides
                        else
                        {
                            return "..." + pageData.pageTitle.substr(offset + 3, available - 6) + "...";
                        }
                    };

                string display = get_display();

                u32 left = (coreData.innerW - (u32)display.size()) / 2;
                u32 right = coreData.innerW - (u32)display.size() - left;

                string lbar{}, rbar{};
                lbar.reserve(left * 3);
                rbar.reserve(right * 3);

                for (u32 i = 0; i < left; ++i) lbar += "─";
                for (u32 i = 0; i < right; ++i) rbar += "─";

                coreData.frame << "┌" << lbar << display << rbar << "┐";
            };

        auto draw_page_box = [&]() -> u32
            {
                u32 w = scast<u32>(totalSize.x);
                u32 h = scast<u32>(totalSize.y);

                u32 pageH = h - 3; //dont draw in bottom three rows

                coreData.innerW = w - 2;
                pageData.innerPageH = pageH - 2;

                string horizontalBar{};
                horizontalBar.reserve(coreData.innerW * 3);
                for (u32 i = 0; i < coreData.innerW; ++i) horizontalBar += "─";

                if (!coreData.isResizeDirty
                    && !coreData.isUserTextUpdateDirty)
                {
                    //save cursor position
                    coreData.frame << "\x1b[s";
                    //move to top-left
                    coreData.frame << "\x1b[1;1H";  

                    draw_top_border(horizontalBar, w);

                    //restore cursor position
                    coreData.frame << "\x1b[u";
                    
                    if (!write_to_console(std::move(coreData.frame).str()))
                    {
                        ForceClose(
                            "KalaCLI core error",
                            "Failed to write to console!");
                    }

                    coreData.frame.str("");
                    coreData.frame.clear();

                    return pageH + 1;
                }

                string err = clear_screen();
                if (!err.empty())
                {
                    ForceClose(
                        "KalaCLI core error",
                        "Failed to clear console screen! Reason: " + err);
                }

				coreData.frame << "\x1b[1;1H";
				draw_top_border(horizontalBar, w);

				auto draw_middle = [&]() -> void
                    {
                        int total{};
                        {
                            lock_guard<mutex> lock(coreData.externalMutex);

                            if (!pageData.isWrapped) total = scast<int>(pageData.pageCount);
                            else
                            {
                                for (u32 i = 0; i < pageData.pageCount; ++i)
                                {
                                    total += count_wrapped_lines(pageData.pageContent[
                                        (pageData.pageHead + i) % MAX_PAGE_LINES]);
                                }
                            }
                        }

                        u32 topRange{};
                        u32 bottomRange{};

                        if (pageData.pageScrollRange.first < pageData.innerPageH
                            && pageData.pageScrollRange.second
                            < pageData.innerPageH - pageData.pageScrollRange.first)
                        {
                            topRange = pageData.pageScrollRange.first;
                            bottomRange = pageData.pageScrollRange.second;
                        }

                        u32 scrollHeight = pageData.innerPageH - topRange - bottomRange;
                        u32 maxTop = scast<u32>(max(0, total - (int)scrollHeight));

                        if (pageData.hasAppendedConsoleText
                            || pageData.hasWrittenCommand)
                        {
                            if (pageData.hasWrittenCommand
                                || !coreData.inPageMode)
                            {
                                pageData.pageTop = maxTop;
                                pageData.pageSelection = max(0, total - 1);
                            }
                            pageData.hasAppendedConsoleText = false;
                            pageData.hasWrittenCommand = false;
                        }
                        else
                        {
                            pageData.pageTop = clamp(
								pageData.pageTop,
								0u,
								maxTop);
                            pageData.pageSelection = clamp(
								pageData.pageSelection,
								0u,
								scast<u32>(max(0, total - 1)));

                            if (pageData.pageSelection < pageData.pageTop)
                            {
                                pageData.pageTop = pageData.pageSelection;
                            }
                            if (pageData.pageSelection >= pageData.pageTop + scrollHeight)
                            {
                                pageData.pageTop = pageData.pageSelection - scrollHeight + 1;
                            }

                            pageData.pageTop = min(pageData.pageTop, maxTop);
                        }

                        pageData.renderedPageContent.clear();
                        pageData.renderedPageContent.reserve(scrollHeight);

                        u32 visibleStart = pageData.pageTop;
                        u32 visibleEnd = visibleStart + scrollHeight;

                        {
                            lock_guard<mutex> lock(coreData.externalMutex);
                            u32 firstRow = pageData.isWrapped ? 0 : visibleStart;
                            u32 absIdx = firstRow; //absolute rendered index
                            for (u32 i = firstRow; i < pageData.pageCount && pageData.renderedPageContent.size() < scrollHeight; ++i)
                            {
                                const string& src = pageData.pageContent[(pageData.pageHead + i) % MAX_PAGE_LINES];
                                if (src.empty())
                                {
                                    if (absIdx >= visibleStart
                                        && absIdx < visibleEnd)
                                    {
                                        pageData.renderedPageContent.push_back({ "", i });    
                                    }
                                    absIdx++;
                                    continue;
                                }

                                //wrapping disabled: one page entry = one displayed row
                                if (!pageData.isWrapped)
                                {
                                    if (absIdx >= visibleStart
                                        && absIdx < visibleEnd)
                                    {
                                        pageData.renderedPageContent.push_back({ src, i }); 
                                    }

                                    absIdx++;
                                    continue;
                                }

                                size_t start{};
                                while (start < src.size()
                                    && pageData.renderedPageContent.size() < scrollHeight)
                                {
                                    size_t end{};
                                    size_t remaining = src.size() - start;
                                    bool ellipsis{};

                                    if (remaining <= coreData.innerW) end = src.size();
                                    else
                                    {
                                        size_t searchLimit = start + coreData.innerW;
                                        size_t spacePos = src.rfind(' ', searchLimit);

                                        if (spacePos != string::npos
                                            && spacePos > start
                                            && spacePos <= searchLimit)
                                        {
                                            end = spacePos;
                                        }
                                        else
                                        {
                                            end = start + coreData.innerW;

                                            if (end < src.size()
                                                && coreData.innerW >= 3)
                                            {
                                                ellipsis = true;
                                            }
                                        }
                                    }

                                    if (absIdx >= visibleStart
                                        && absIdx < visibleEnd)
                                    {
                                        string out = ellipsis
                                            ? src.substr(start, coreData.innerW - 3) + "..."
                                            : src.substr(start, end - start);

                                        pageData.renderedPageContent.push_back({ std::move(out), i });
                                    }

                                    if (ellipsis) start = src.size();
                                    else if (end < src.size()
                                        && src[end] == ' ')
                                    {
                                        start = end + 1;

                                        while (start < src.size()
                                            && src[start] == ' ')
                                        {
                                            ++start;
                                        }
                                    }
                                    else start = end;

                                    absIdx++;

                                    if (absIdx >= visibleEnd
                                        && pageData.renderedPageContent.size() >= scrollHeight)
                                    {
                                        break;
                                    }
                                }

                                if (absIdx >= visibleEnd) break;
                            }
                        }

                        for (u32 i = 0; i < pageData.innerPageH; ++i)
                        {
                            bool inScrollRegion = i >= topRange
                                && i < pageData.innerPageH - bottomRange;

                            u32 contentIndex = inScrollRegion ? i - topRange : 0;

                            string line = (inScrollRegion
                                && contentIndex < pageData.renderedPageContent.size())
                                ? pageData.renderedPageContent[contentIndex].first
                                : "";

                            //apply persistent row overrides
                            {
                                lock_guard<mutex> lock(coreData.externalMutex);

                                for (const OverwrittenRow& row : pageData.overwrittenRows)
                                {
                                    //ignore rows outside the current visible area
                                    if (row.row >= pageData.innerPageH) continue;

                                    u32 targetRow = row.direction == PageDirection::UP
                                        ? pageData.innerPageH - 1 - row.row
                                        : row.row;

                                    if (targetRow == i) line = row.content;
                                }
                            }

                            if (line.size() < coreData.innerW)
                            {
                                line += string(coreData.innerW - line.size(), ' ');
                            }
                            else if (line.size() > coreData.innerW)
                            {
                                if (coreData.innerW >= 3) line = line.substr(0, coreData.innerW - 3) + "...";
                                else line = line.substr(0, coreData.innerW);
                            }

                            u32 absRow = pageData.pageTop + contentIndex;
                            
                            coreData.frame << "\x1b[" << (i + 2) << ";1H";
                            
                            if (coreData.inPageMode
                                && inScrollRegion
                                && absRow == pageData.pageSelection)
                            {
                                coreData.frame << "│\x1b[7m" << line << "\x1b[0m│";
                            }
                            else coreData.frame << "│" << line << "│";
                        }
                    };
                    
                draw_middle();

                //bottom border
                coreData.frame << "\x1b[" << pageH << ";1H";
                coreData.frame << "└" << horizontalBar << "┘";

                return pageH + 1;
            };

        u32 inputStartRow = draw_page_box();

        auto draw_input_box = [&]() -> void
            {
                bool fullUpdate =
                    coreData.isResizeDirty
                    || coreData.isUserTextUpdateDirty;

                if (!fullUpdate
                    && !coreData.isInputDirty)
                {
                    return;
                }

                ostringstream inputFrame{};
                ostringstream& frame = fullUpdate
                    ? coreData.frame
                    : inputFrame;

                string horizontalBar{};
                horizontalBar.reserve(coreData.innerW * 3);

                for (u32 i = 0; i < coreData.innerW; ++i) horizontalBar += "─";

				//enforce max input length
				if (inputData.typedText.size() > MAX_INPUT_LENGTH)
				{
					inputData.typedText.resize(MAX_INPUT_LENGTH);
				}

				//clamp scroll offset to valid range
				if (inputData.typedText.size() <= coreData.innerW) inputData.inputScrollOffset = 0;
				else
				{
					//keep cursor visible
					if (coreData.cursorPos < inputData.inputScrollOffset)
					{
						inputData.inputScrollOffset = coreData.cursorPos;
					}
					else if (coreData.cursorPos >= inputData.inputScrollOffset + coreData.innerW)
					{
						inputData.inputScrollOffset = coreData.cursorPos - coreData.innerW + 1;
					}

					//clamp max scroll
					u32 maxScroll = inputData.typedText.size() > coreData.innerW
						? inputData.typedText.size() - coreData.innerW + 1
						: 0;
					if (inputData.inputScrollOffset > maxScroll)
					{
						inputData.inputScrollOffset = maxScroll;
					}
				}

				//what is actually visible in input box
				string visibleText{};
				if (inputData.typedText.size() <= coreData.innerW) visibleText = inputData.typedText;
				else
				{
					visibleText = inputData.typedText.substr(inputData.inputScrollOffset, coreData.innerW);
				}

                u32 pad = coreData.innerW > visibleText.size()
                    ? coreData.innerW - visibleText.size()
                    : 0;

                //snap cursor to where page box stopped
                frame << "\x1b[" << inputStartRow << ";1H";

                //top border
                frame << "┌" << horizontalBar << "┐";
                //middle
                frame << "\x1b[" << (inputStartRow + 1) << ";1H";
                frame << "│" << visibleText << string(pad, ' ') << "│";
                //bottom border
                frame << "\x1b[" << (inputStartRow + 2) << ";1H";
                frame << "└" << horizontalBar << "┘";
                
                //snap cursor to input pos start
                frame << "\x1b[" << (inputStartRow + 1) << ";" << 2 << "H";

                //paste visible text + clear remainder
                frame << visibleText << string(pad, ' ');

                //move cursor to visible cursorPos
				u32 visibleCursor = (coreData.cursorPos >= inputData.inputScrollOffset)
					? coreData.cursorPos - inputData.inputScrollOffset
					: 0;
				if (visibleCursor > coreData.innerW) visibleCursor = coreData.innerW;

                frame << "\x1b[" << (inputStartRow + 1) << ";" << (2 + visibleCursor) << "H";

                if (!fullUpdate
                    && !write_to_console(std::move(inputFrame).str()))
                {
                    ForceClose(
                        "KalaCLI core error",
                        "Failed to write to console!");
                }
            };

        draw_input_box();

        if (coreData.isResizeDirty
            || coreData.isUserTextUpdateDirty)
        {
            if (!write_to_console(std::move(coreData.frame).str()))
            {
                ForceClose(
                    "KalaCLI core error",
                    "Failed to write to console!");
            }
        }

        coreData.frame.str("");
        coreData.frame.clear();

        coreData.isResizeDirty = false;
        coreData.isInputDirty = false;
        coreData.isUserTextUpdateDirty = false;
    }

	void KalaCLICore::ForceClose(
		const string& target,
		const string& reason)
	{
		Log::Print(
			"\n================"
			"\nFORCE CLOSE"
			"\n================\n",
			true);

		Log::Print(
			reason,
			target,
			LogType::LOG_ERROR,
			2,
			true,
			TimeFormat::TIME_NONE,
			DateFormat::DATE_NONE);

#ifdef _WIN32
		__debugbreak();
#else
		raise(SIGTRAP);
#endif

		abort();
	}
}
