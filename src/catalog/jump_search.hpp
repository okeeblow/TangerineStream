#pragma once

#include "core/model.hpp"
#include <windows.h>
#include <filesystem>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <thread>

namespace tangerine {

struct JumpMatch {
    Id key;
    std::wstring title;
};

// Requests and results belong to one open dialog. The UI only publishes the
// latest query and the list view asks for the visible rows as it paints them.
class JumpSearch {
public:
    JumpSearch(std::filesystem::path database, HWND dialog, UINT ready);
    ~JumpSearch();
    void request(std::wstring text, Id server, std::string library = {}, bool refreshIndex = false);
    bool take(std::vector<JumpMatch>& matches, std::wstring& error);
private:
    void run();
    std::filesystem::path database_;
    HWND dialog_;
    UINT ready_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::atomic<unsigned> revision_{0};
    std::atomic<bool> stopping_{false};
    unsigned completed_ = 0;
    std::wstring query_, error_;
    Id server_ = 0;
    std::string library_;
    bool refreshIndex_ = true;
    std::vector<JumpMatch> matches_;
    std::thread worker_;
};
}
