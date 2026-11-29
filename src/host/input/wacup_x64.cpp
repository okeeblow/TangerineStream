#include "host/input/input_decoder.hpp"
#include "tangerine_product.h"

namespace tangerine::wacup {

void configureInput(InputModule& input, decltype(InputModule::Init) init,
                    decltype(InputModule::Play) play, decltype(InputModule::SetPause) setPause) {
    input.version = inputVersion;
    input.description = TS_PRODUCT_NAME_W L" Input v" TS_VERSION_STRING;
    input.Init = init;
    input.Play = play;
    input.SetPause = setPause;
    // winampGetInModule2 exposes a single descriptor with lazily queried extensions.
    static InputModule& registeredInput = input;
    static wchar_t extensions[] = L"TSTREAM\0" TS_PRODUCT_NAME_W L" track\0";
    input.GetFileExtensions = [] { registeredInput.FileExtensions = extensions; };
    input.GetFileExtensions();
}

} // namespace tangerine::wacup

namespace tangerine {

bool InputDecoder::start(HostInputModule& owner, HostInputModule& decoder, const wchar_t* file,
                         int startMilliseconds, bool) {
    borrowOutput(owner, decoder);
    if (decoder.Play(file, startMilliseconds) == 0) return true;
    release();
    return false;
}

void InputDecoder::release() { restoreOutput(); }

void InputDecoder::pause(bool value) {
    if (module_->SetPause) module_->SetPause(value);
}

} // namespace tangerine
