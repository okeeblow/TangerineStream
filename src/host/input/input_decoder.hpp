#pragma once

#include "host/player_sdk.hpp"
#ifndef _WIN64
#include <string>
#endif

namespace tangerine {

// The selected decoder borrows Tangerine's output for the lifetime of one file.
class InputDecoder {
public:
    bool start(HostInputModule& owner, HostInputModule& decoder, const wchar_t* file,
               int startMilliseconds, bool lateHostCallbacks);
    void stop() {
        if (module_) {
            module_->Stop();
            release();
        }
    }
    void pause(bool value);
    explicit operator bool() const { return module_ != nullptr; }
    HostInputModule* operator->() const { return module_; }

private:
    void borrowOutput(HostInputModule& owner, HostInputModule& decoder) {
        previousOutput_ = decoder.outMod;
        decoder.outMod = owner.outMod;
        module_ = &decoder;
    }
    void release();
    void restoreOutput() {
        module_->outMod = previousOutput_;
        module_ = nullptr;
    }
    HostInputModule* module_ = nullptr;
    decltype(HostInputModule::outMod) previousOutput_ = nullptr;
#ifndef _WIN64
    In_Module previousCallbacks_{};
    std::string ansiFilename_;
    bool restoreCallbacks_ = false;
#endif
};

} // namespace tangerine
