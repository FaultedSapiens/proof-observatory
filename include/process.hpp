#pragma once

#include <chrono>
#include <string>
#include <vector>

struct ProcessResult
{
    int exit_code = -1;
    bool timed_out = false;
    bool interrupted = false;
    std::string output;
    std::string error_output;
};

ProcessResult run_command(
    const std::string& command,
    const std::string& working_directory,
    std::chrono::milliseconds timeout = std::chrono::milliseconds::zero()
);

ProcessResult run_program(
    const std::string& executable,
    const std::vector<std::string>& arguments,
    const std::string& working_directory,
    std::chrono::milliseconds timeout = std::chrono::milliseconds::zero()
);
