#include "simulation.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <cmath>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

int main()
{
    namespace fs = std::filesystem;
    const fs::path output = fs::temp_directory_path() / "proof_observatory_simulation_test";
    const fs::path repeat = fs::temp_directory_path() / "proof_observatory_simulation_repeat_test";
    const fs::path split = fs::temp_directory_path() / "proof_observatory_simulation_split_test";
    const fs::path validation = fs::temp_directory_path() / "proof_observatory_simulation_validation_test";
    fs::remove_all(output);
    fs::remove_all(repeat);
    fs::remove_all(split);
    fs::remove_all(validation);
    SimulationConfig config;
    config.nx = 16;
    config.ny = 16;
    config.steps = 6;
    config.output_every = 2;
    config.checkpoint_every = 2;
    config.poisson_iterations = 200;
    if (run_simulation(config, output) != 0) return 1;
    for (const auto& name : {"run.json", "diagnostics.csv", "field_6.vtk", "vorticity_6.svg", "checkpoint.json"})
    {
        const auto file = output / name;
        if (!fs::exists(file) || fs::file_size(file) == 0)
        {
            std::cerr << "missing simulation output: " << name << '\n';
            return 2;
        }
    }
    std::ifstream csv(output / "diagnostics.csv");
    std::string content((std::istreambuf_iterator<char>(csv)), {});
    csv.close();
    if (content.find("max_abs_vorticity") == std::string::npos ||
        static_cast<std::size_t>(std::count(content.begin(), content.end(), '\n')) < 5)
    {
        std::cerr << "diagnostics output is invalid\n";
        return 3;
    }
    if (run_simulation(config, repeat) != 0) return 4;
    for (const auto& name : {"diagnostics.csv", "field_6.vtk", "vorticity_6.svg", "checkpoint.json"})
    {
        std::ifstream first(output / name, std::ios::binary), second(repeat / name, std::ios::binary);
        const std::string first_bytes((std::istreambuf_iterator<char>(first)), {});
        const std::string second_bytes((std::istreambuf_iterator<char>(second)), {});
        if (first_bytes != second_bytes)
        {
            std::cerr << "simulation output is not deterministic: " << name << '\n';
            return 5;
        }
    }

    SimulationConfig partial = config;
    partial.stop_after_step = 4;
    if (run_simulation(partial, split) != 0) return 6;
    SimulationConfig resumed = config;
    resumed.restart_from = split / "checkpoint.json";
    if (run_simulation(resumed, split) != 0) return 7;
    for (const auto& name : {"diagnostics.csv", "field_6.vtk", "vorticity_6.svg", "checkpoint.json"})
    {
        std::ifstream continuous(output / name, std::ios::binary), restarted(split / name, std::ios::binary);
        const std::string a((std::istreambuf_iterator<char>(continuous)), {});
        const std::string b((std::istreambuf_iterator<char>(restarted)), {});
        if (a != b)
        {
            std::cerr << "checkpoint/restart differs from uninterrupted run: " << name << '\n';
            return 8;
        }
    }
    bool rejected_mismatch = false;
    try
    {
        SimulationConfig mismatch = config;
        mismatch.viscosity *= 2;
        mismatch.restart_from = split / "checkpoint.json";
        run_simulation(mismatch, split);
    }
    catch (const std::exception&) { rejected_mismatch = true; }
    if (!rejected_mismatch)
    {
        std::cerr << "restart accepted a checkpoint with a different physics configuration\n";
        return 9;
    }

    SimulationConfig shear = config;
    shear.initial_condition = "shear";
    shear.steps = 8;
    shear.output_every = 1;
    shear.checkpoint_every = 0;
    shear.dt = 0.0002;
    if (run_simulation(shear, validation) != 0) return 10;
    std::ifstream diagnostics(validation / "diagnostics.csv");
    std::string row;
    std::getline(diagnostics, row); // header
    double previous_energy = std::numeric_limits<double>::infinity();
    double previous_enstrophy = std::numeric_limits<double>::infinity();
    std::size_t rows = 0;
    while (std::getline(diagnostics, row))
    {
        std::istringstream fields(row);
        std::string cell;
        std::vector<double> values;
        while (std::getline(fields, cell, ',')) values.push_back(std::stod(cell));
        if (values.size() != 10 || !std::isfinite(values[2]) || !std::isfinite(values[3]) ||
            !std::isfinite(values[4]) || !std::isfinite(values[5]) || !std::isfinite(values[9]))
        {
            std::cerr << "diagnostics contain missing/non-finite numerical evidence\n";
            return 11;
        }
        if (values[3] > previous_energy + 1e-10 || values[4] > previous_enstrophy + 1e-10)
        {
            std::cerr << "unforced viscous shear flow gained energy or enstrophy\n";
            return 12;
        }
        if (values[5] > 1e-9 || values[9] > 1e-8 || values[8] > 1.0)
        {
            std::cerr << "solver diagnostics exceeded divergence/residual/CFL validation bounds\n";
            return 13;
        }
        previous_energy = values[3];
        previous_enstrophy = values[4];
        ++rows;
    }
    if (rows != shear.steps + 1) return 14;

    bool rejected_invalid_config = false;
    try
    {
        SimulationConfig invalid = config;
        invalid.dt = std::numeric_limits<double>::quiet_NaN();
        run_simulation(invalid, validation);
    }
    catch (const std::invalid_argument&) { rejected_invalid_config = true; }
    if (!rejected_invalid_config)
    {
        std::cerr << "solver accepted a non-finite time step\n";
        return 15;
    }

    const fs::path malformed_checkpoint = validation / "malformed-checkpoint.json";
    { std::ofstream bad(malformed_checkpoint); bad << "not a checkpoint"; }
    bool rejected_malformed_checkpoint = false;
    try
    {
        SimulationConfig invalid = config;
        invalid.restart_from = malformed_checkpoint;
        run_simulation(invalid, validation);
    }
    catch (const std::exception&) { rejected_malformed_checkpoint = true; }
    if (!rejected_malformed_checkpoint)
    {
        std::cerr << "solver accepted a malformed checkpoint\n";
        return 16;
    }

    diagnostics.close();
    fs::remove_all(output);
    fs::remove_all(repeat);
    fs::remove_all(split);
    fs::remove_all(validation);
    return 0;
}
