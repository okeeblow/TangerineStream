#include "host/input/input_decoder.hpp"
#include "host/compat/winamp-2.9x/player.hpp"

namespace tangerine {

bool InputDecoder::start(HostInputModule& owner, HostInputModule& decoder, const wchar_t* file,
                         int, bool lateHostCallbacks) {
    if (!(decoder.version & IN_UNICODE)) {
        ansiFilename_ = toHostFilename(file);
        file = reinterpret_cast<const wchar_t*>(ansiFilename_.c_str());
    }
    restoreCallbacks_ = lateHostCallbacks;
    if (restoreCallbacks_) {
        copyLegacyHostCallbacks(previousCallbacks_, decoder);
        copyLegacyHostCallbacks(decoder, owner);
    }
    borrowOutput(owner, decoder);
    if (decoder.Play(file) == 0) return true;
    release();
    return false;
}

void InputDecoder::release() {
    if (restoreCallbacks_) copyLegacyHostCallbacks(*module_, previousCallbacks_);
    restoreOutput();
    ansiFilename_.clear();
}

void InputDecoder::pause(bool value) {
    auto callback = value ? module_->Pause : module_->UnPause;
    if (callback) callback();
}

} // namespace tangerine
