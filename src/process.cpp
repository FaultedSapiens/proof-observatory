#include "process.hpp"

#include <array>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <cerrno>
#include <csignal>
#include <cstring>
#include <mutex>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{

#ifdef _WIN32
class WinHandle
{
public:
    explicit WinHandle(HANDLE handle = nullptr) : handle_(handle) {}
    ~WinHandle() { if (handle_ && handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_); }
    WinHandle(const WinHandle&) = delete;
    WinHandle& operator=(const WinHandle&) = delete;
    WinHandle(WinHandle&& other) noexcept : handle_(other.release()) {}
    WinHandle& operator=(WinHandle&& other) noexcept
    {
        if (this != &other)
        {
            if (handle_ && handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
            handle_ = other.release();
        }
        return *this;
    }
    HANDLE get() const { return handle_; }
    HANDLE release() { HANDLE value = handle_; handle_ = nullptr; return value; }
private:
    HANDLE handle_;
};

std::atomic<bool> console_interrupted{false};
BOOL WINAPI process_console_handler(DWORD event)
{
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT || event == CTRL_CLOSE_EVENT)
    {
        console_interrupted.store(true);
        return TRUE;
    }
    return FALSE;
}

std::wstring widen(const std::string& value)
{
    if (value.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0);
    if (size <= 0) throw std::runtime_error("Invalid UTF-8 argument passed to process runner");
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                        static_cast<int>(value.size()), result.data(), size);
    return result;
}

std::wstring quote_argument(const std::wstring& value)
{
    if (!value.empty() && value.find_first_of(L" \t\n\v\"") == std::wstring::npos)
        return value;
    std::wstring result(1, L'"');
    std::size_t slashes = 0;
    for (const wchar_t c : value)
    {
        if (c == L'\\') { ++slashes; continue; }
        if (c == L'"')
        {
            result.append(slashes * 2 + 1, L'\\');
            result.push_back(L'"');
        }
        else
        {
            result.append(slashes, L'\\');
            result.push_back(c);
        }
        slashes = 0;
    }
    result.append(slashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

std::wstring command_line(const std::vector<std::wstring>& arguments)
{
    std::wstring line;
    for (const auto& argument : arguments)
    {
        if (!line.empty()) line.push_back(L' ');
        line += quote_argument(argument);
    }
    return line;
}

void append_pipe(HANDLE pipe, std::string& output)
{
    std::array<char, 8192> buffer{};
    DWORD count = 0;
    while (ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr) && count > 0)
        output.append(buffer.data(), count);
}

ProcessResult run_process(const std::vector<std::wstring>& arguments,
                          const std::wstring& working_directory,
                          std::chrono::milliseconds timeout)
{
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE out_read_raw = nullptr, out_write_raw = nullptr;
    HANDLE err_read_raw = nullptr, err_write_raw = nullptr;
    if (!CreatePipe(&out_read_raw, &out_write_raw, &security, 0) ||
        !CreatePipe(&err_read_raw, &err_write_raw, &security, 0))
    {
        if (out_read_raw) CloseHandle(out_read_raw);
        if (out_write_raw) CloseHandle(out_write_raw);
        if (err_read_raw) CloseHandle(err_read_raw);
        if (err_write_raw) CloseHandle(err_write_raw);
        throw std::runtime_error("Failed to create subprocess output pipes (Windows error " +
                                 std::to_string(GetLastError()) + ")");
    }
    WinHandle out_read(out_read_raw), out_write(out_write_raw);
    WinHandle err_read(err_read_raw), err_write(err_write_raw);
    if (!SetHandleInformation(out_read.get(), HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(err_read.get(), HANDLE_FLAG_INHERIT, 0))
        throw std::runtime_error("Failed to configure subprocess output pipes");

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = out_write.get();
    startup.hStdError = err_write.get();
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION process{};
    std::wstring mutable_line = command_line(arguments);
    const BOOL created = CreateProcessW(nullptr, mutable_line.data(), nullptr, nullptr, TRUE,
                                         CREATE_NO_WINDOW, nullptr,
                                         working_directory.empty() ? nullptr : working_directory.c_str(),
                                         &startup, &process);
    if (!created)
        throw std::runtime_error("Failed to launch subprocess (Windows error " +
                                 std::to_string(GetLastError()));

    WinHandle process_handle(process.hProcess), thread_handle(process.hThread);
    // Keep the shell and every descendant in one killable lifetime. Lake and
    // WSL launch helper processes; terminating only cmd.exe leaves children
    // holding the output pipes open and can hang the reader joins forever.
    WinHandle job(CreateJobObjectW(nullptr, nullptr));
    if (!job.get())
    {
        TerminateProcess(process_handle.get(), 1);
        WaitForSingleObject(process_handle.get(), INFINITE);
        throw std::runtime_error("Failed to create subprocess job (Windows error " +
                                 std::to_string(GetLastError()) + ")");
    }
    if (!AssignProcessToJobObject(job.get(), process_handle.get()))
    {
        const DWORD error = GetLastError();
        TerminateProcess(process_handle.get(), 1);
        WaitForSingleObject(process_handle.get(), INFINITE);
        throw std::runtime_error("Failed to assign subprocess to job (Windows error " +
                                 std::to_string(error) + ")");
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits{};
    job_limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
                                 &job_limits, sizeof(job_limits)))
    {
        const DWORD error = GetLastError();
        TerminateJobObject(job.get(), 1);
        WaitForSingleObject(process_handle.get(), INFINITE);
        throw std::runtime_error("Failed to configure subprocess job cleanup (Windows error " +
                                 std::to_string(error) + ")");
    }
    out_write = WinHandle{};
    err_write = WinHandle{};
    ProcessResult result;
    console_interrupted.store(false);
    if (!SetConsoleCtrlHandler(process_console_handler, TRUE))
        throw std::runtime_error("Failed to install subprocess interruption handler");
    std::thread stdout_reader(append_pipe, out_read.get(), std::ref(result.output));
    std::thread stderr_reader(append_pipe, err_read.get(), std::ref(result.error_output));
    const auto timeout_count = timeout.count();
    const auto started = std::chrono::steady_clock::now();
    DWORD wait_result = WAIT_TIMEOUT;
    while (wait_result == WAIT_TIMEOUT)
    {
        wait_result = WaitForSingleObject(process_handle.get(), 50);
        if (wait_result != WAIT_TIMEOUT) break;
        if (console_interrupted.load())
        {
            result.interrupted = true;
            TerminateJobObject(job.get(), ERROR_CANCELLED);
            wait_result = WaitForSingleObject(process_handle.get(), INFINITE);
            break;
        }
        if (timeout_count > 0 && std::chrono::steady_clock::now() - started >= timeout)
        {
            result.timed_out = true;
            TerminateJobObject(job.get(), ERROR_TIMEOUT);
            wait_result = WaitForSingleObject(process_handle.get(), INFINITE);
            break;
        }
    }
    SetConsoleCtrlHandler(process_console_handler, FALSE);
    if (wait_result != WAIT_OBJECT_0)
    {
        TerminateProcess(process_handle.get(), 1);
        stdout_reader.join();
        stderr_reader.join();
        throw std::runtime_error("Failed waiting for subprocess completion");
    }
    DWORD exit_code = 0;
    if (!GetExitCodeProcess(process_handle.get(), &exit_code))
    {
        stdout_reader.join();
        stderr_reader.join();
        throw std::runtime_error("Failed to retrieve subprocess exit code");
    }
    stdout_reader.join();
    stderr_reader.join();
    result.exit_code = result.interrupted ? 130 : result.timed_out ? 124 : static_cast<int>(exit_code);
    return result;
}

bool wsl_unc_to_linux(const std::string& path, std::string& distro, std::string& linux_path)
{
    std::string_view remainder;
    if (path.rfind("\\\\wsl.localhost\\", 0) == 0)
        remainder = std::string_view(path).substr(16);
    else if (path.rfind("\\\\wsl$\\", 0) == 0)
        remainder = std::string_view(path).substr(7);
    else
        return false;

    const auto separator = remainder.find('\\');
    if (separator == std::string_view::npos)
        throw std::runtime_error("WSL UNC path must include a distribution and Linux path");
    distro.assign(remainder.substr(0, separator));
    linux_path.assign(remainder.substr(separator));
    for (char& c : linux_path) if (c == '\\') c = '/';
    return true;
}
#else
class Fd
{
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() { if (fd_ >= 0) ::close(fd_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd_(other.release()) {}
    Fd& operator=(Fd&& other) noexcept
    {
        if (this != &other) { if (fd_ >= 0) ::close(fd_); fd_ = other.release(); }
        return *this;
    }
    int get() const { return fd_; }
    int release() { const int value = fd_; fd_ = -1; return value; }
private:
    int fd_;
};

volatile std::sig_atomic_t interrupted_signal = 0;
void record_signal(int signal_number) { interrupted_signal = signal_number; }
void install_interrupt_handlers()
{
    static std::once_flag installed;
    std::call_once(installed, [] {
        struct sigaction action{};
        action.sa_handler = record_signal;
        sigemptyset(&action.sa_mask);
        action.sa_flags = 0;
        (void)::sigaction(SIGINT, &action, nullptr);
        (void)::sigaction(SIGTERM, &action, nullptr);
    });
}

void append_pipe(int fd, std::string& output)
{
    std::array<char, 8192> buffer{};
    for (;;)
    {
        const auto count = ::read(fd, buffer.data(), buffer.size());
        if (count > 0) output.append(buffer.data(), static_cast<std::size_t>(count));
        else if (count < 0 && errno == EINTR) continue;
        else break;
    }
}

ProcessResult run_process(const std::string& command, const std::string& working_directory,
                          std::chrono::milliseconds timeout)
{
    install_interrupt_handlers();
    interrupted_signal = 0;
    int out[2]{-1, -1}, err[2]{-1, -1};
    if (::pipe(out) != 0 || ::pipe(err) != 0)
    {
        const int error = errno;
        if (out[0] >= 0) { ::close(out[0]); ::close(out[1]); }
        if (err[0] >= 0) { ::close(err[0]); ::close(err[1]); }
        throw std::runtime_error("Failed to create subprocess pipes: " + std::string(std::strerror(error)));
    }
    Fd out_read(out[0]), out_write(out[1]), err_read(err[0]), err_write(err[1]);
    const pid_t child = ::fork();
    if (child < 0) throw std::runtime_error("Failed to fork subprocess: " + std::string(std::strerror(errno)));
    if (child == 0)
    {
        (void)::setpgid(0, 0);
        if (!working_directory.empty() && ::chdir(working_directory.c_str()) != 0)
        {
            const std::string message = "Cannot change working directory: " + std::string(std::strerror(errno)) + "\n";
            const auto ignored_write = ::write(STDERR_FILENO, message.data(), message.size());
            (void)ignored_write;
            _exit(126);
        }
        if (::dup2(out_write.get(), STDOUT_FILENO) < 0 || ::dup2(err_write.get(), STDERR_FILENO) < 0) _exit(126);
        ::close(out_read.get()); ::close(out_write.get());
        ::close(err_read.get()); ::close(err_write.get());
        ::execl("/bin/bash", "bash", "-lc", command.c_str(), static_cast<char*>(nullptr));
        const std::string message = "Cannot execute /bin/bash: " + std::string(std::strerror(errno)) + "\n";
        const auto ignored_write = ::write(STDERR_FILENO, message.data(), message.size());
        (void)ignored_write;
        _exit(127);
    }
    (void)::setpgid(child, child);
    out_write = Fd{}; err_write = Fd{};
    ProcessResult result;
    std::thread stdout_reader(append_pipe, out_read.get(), std::ref(result.output));
    std::thread stderr_reader(append_pipe, err_read.get(), std::ref(result.error_output));
    const auto start = std::chrono::steady_clock::now();
    int status = 0;
    bool reaped = false;
    while (!reaped)
    {
        const pid_t waited = ::waitpid(child, &status, WNOHANG);
        if (waited == child) { reaped = true; break; }
        if (waited < 0 && errno != EINTR)
        {
            const int error = errno;
            (void)::kill(-child, SIGKILL);
            (void)::waitpid(child, &status, 0);
            stdout_reader.join(); stderr_reader.join();
            throw std::runtime_error("Failed waiting for subprocess: " + std::string(std::strerror(error)));
        }
        const bool interrupted = interrupted_signal != 0;
        if (interrupted || (timeout.count() > 0 && std::chrono::steady_clock::now() - start >= timeout))
        {
            result.interrupted = interrupted;
            result.timed_out = !interrupted;
            (void)::kill(-child, SIGTERM);
            const auto grace_end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (std::chrono::steady_clock::now() < grace_end)
            {
                if (!reaped && ::waitpid(child, &status, WNOHANG) == child) reaped = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            // Descendants may keep inherited pipe handles open after the shell
            // exits; always kill the remaining process group before joining readers.
            (void)::kill(-child, SIGKILL);
            if (!reaped)
            {
                (void)::kill(-child, SIGKILL);
                while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
                reaped = true;
            }
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    stdout_reader.join(); stderr_reader.join();
    if (result.timed_out) result.exit_code = 124;
    else if (result.interrupted) result.exit_code = 128 + static_cast<int>(interrupted_signal ? interrupted_signal : SIGINT);
    else if (WIFEXITED(status)) result.exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
    {
        const int signal = WTERMSIG(status);
        result.interrupted = signal == SIGINT || signal == SIGTERM || signal == SIGHUP;
        result.exit_code = 128 + signal;
    }
    return result;
}
#endif

} // namespace

ProcessResult run_command(const std::string& command, const std::string& working_directory,
                          std::chrono::milliseconds timeout)
{
#ifdef _WIN32
    std::string distro, linux_path;
    std::string normalized_directory = working_directory;
    if (normalized_directory.rfind("\\wsl.localhost\\", 0) == 0 ||
        normalized_directory.rfind("\\wsl$\\", 0) == 0)
        normalized_directory.insert(normalized_directory.begin(), '\\');
    if (wsl_unc_to_linux(normalized_directory, distro, linux_path))
    {
        return run_process({L"wsl.exe", L"--distribution", widen(distro), L"--cd",
                            widen(linux_path), L"--exec", L"/bin/bash", L"-lc", widen(command)}, {}, timeout);
    }
    return run_process({L"cmd.exe", L"/D", L"/S", L"/C", widen(command)}, widen(working_directory), timeout);
#else
    return run_process(command, working_directory, timeout);
#endif
}

ProcessResult run_program(const std::string& executable, const std::vector<std::string>& arguments,
                          const std::string& working_directory, std::chrono::milliseconds timeout)
{
#ifdef _WIN32
    std::vector<std::wstring> wide;
    wide.reserve(arguments.size() + 1);
    wide.push_back(widen(executable));
    for (const auto& argument : arguments) wide.push_back(widen(argument));
    return run_process(wide, widen(working_directory), timeout);
#else
    auto quote = [](const std::string& value) {
        std::string result = "'";
        for (const char c : value) result += c == '\'' ? "'\\''" : std::string(1, c);
        return result + "'";
    };
    std::string command = quote(executable);
    for (const auto& argument : arguments) command += " " + quote(argument);
    return run_command(command, working_directory, timeout);
#endif
}
