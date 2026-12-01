#pragma once

#include <filesystem>
#include <string>
#include <vector>

int run_visualizer(const std::filesystem::path& artifact_root,
                   const std::vector<std::filesystem::path>& reports,
                   const std::filesystem::path& simulation_dir,
                   const std::filesystem::path& workdir,
                   const std::filesystem::path& application,
                   unsigned short port,
                   bool open_browser = true);
