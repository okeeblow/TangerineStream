#include <crtdbg.h>

namespace {
// Each plug-in links its own static CRT, which checks its heap on unload.
struct LeakCheck {
    LeakCheck() {
        const int flags = _CrtSetDbgFlag(_CRTDBG_REPORT_FLAG);
        _CrtSetDbgFlag(flags | _CRTDBG_LEAK_CHECK_DF);
    }
};

LeakCheck leak_check;
}
