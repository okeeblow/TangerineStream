#pragma once

#include <windows.h>
#include <cstdint>

// The SDK treats an undefined _MSC_VER as old MSVC and typedefs intptr_t to int.
#ifndef _MSC_VER
#define _MSC_VER 1900
#define TS_RESTORE_COMPILER
#endif
#include <Winamp/in2.h>
#include <Winamp/wa_ipc.h>
#ifdef TS_RESTORE_COMPILER
#undef _MSC_VER
#undef TS_RESTORE_COMPILER
#endif

#ifdef _WIN64
#include "host/input/wacup_x64.hpp"
namespace tangerine { using HostInputModule = wacup::InputModule; }
#else
namespace tangerine { using HostInputModule = In_Module; }
#endif
