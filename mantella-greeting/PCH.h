#pragma once

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"
#include "REL/Relocation.h"
#include "SKSE/Logger.h"

// CommonLibSSE
#include "RE/T/TESObjectREFR.h"
#include "RE/T/TESForm.h"
#include "RE/B/BGSBaseAlias.h"
#include "RE/B/BSFixedString.h"
#include "RE/B/BSTEvent.h"

// Standard
#include <string>
#include <array>
#include <thread>
#include <atomic>

#ifdef SKYRIM_AE
    #define OFFSET(se, ae) ae
#else
    #define OFFSET(se, ae) se
#endif

using namespace std::literals;
using namespace SKSE::log;
