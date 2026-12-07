#pragma once
#include <windows.h>
#include <filesystem>
#include <vector>

struct PlayerUpdate {
    PCWSTR display_name;
    std::filesystem::path folder;
    std::vector<PCWSTR> executable_names;
    std::vector<std::filesystem::path> destination_files;
};

bool players_ready_to_update(HWND owner, const std::vector<PlayerUpdate>& targets);
