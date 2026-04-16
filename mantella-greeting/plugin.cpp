#include "PCH.h"
#include "MantellaPapyrusInterface.h"
#include "json.h"
#include "logger.h"
#include "ini.h"

#include <string>
#include <thread>
#include <format>

#include <windows.h>
#include <winhttp.h>

using json = nlohmann::json;

// ---------------------------------------------------------------------------
// INI config
// ---------------------------------------------------------------------------
struct Config {
    int    HttpPort          = 5000;
    int    GreetingTimeoutMs = 10000;
    float  GreetingWaitSecs  = 3.0f;
};
static Config g_config;

static int IniHandler(void* user, const char* /*section*/, const char* name, const char* value) {
    auto* cfg = static_cast<Config*>(user);
    if (strcmp(name, "HttpPort")          == 0) cfg->HttpPort          = atoi(value);
    if (strcmp(name, "GreetingTimeoutMs") == 0) cfg->GreetingTimeoutMs = atoi(value);
    if (strcmp(name, "GreetingWaitSecs")  == 0) cfg->GreetingWaitSecs  = static_cast<float>(atof(value));
    return 1;
}

static void LoadConfig() {
    char path[MAX_PATH];
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string ini = std::string(path);
    auto slash = ini.find_last_of("\\/");
    ini = ini.substr(0, slash + 1) + "MantellaGreeting.ini";
    ini_parse(ini.c_str(), IniHandler, &g_config);
    logger::info("Config: port={} timeoutMs={} waitSecs={}", g_config.HttpPort, g_config.GreetingTimeoutMs, g_config.GreetingWaitSecs);
}

// ---------------------------------------------------------------------------
// Conversation guard (BGSListForm 0xE4537 in Mantella.esp)
// ---------------------------------------------------------------------------
static RE::BGSListForm* s_participants = nullptr;

static bool IsConvRunning() {
    if (!s_participants) return false;
    auto* forms = s_participants->scriptAddedTempForms;
    return forms && !forms->empty();
}

// ---------------------------------------------------------------------------
// DTO — all RE fields collected on game thread
// ---------------------------------------------------------------------------
struct GreetingRequestDTO {
    std::string name, race, voiceType, location;
    uint32_t    baseId = 0, refId = 0;
    int         gender = 0, relationshipRank = 0, time = 0;
    bool        isInCombat = false, isEnemy = false;
};

static std::string FmtFormID(RE::FormID id) {
    return std::format("{:06X}", id & 0xFFFFFF);
}

static GreetingRequestDTO CollectDTO(RE::Actor* actor) {
    GreetingRequestDTO dto;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* base   = actor->GetActorBase();

    dto.name   = actor->GetDisplayFullName();
    dto.refId  = actor->GetFormID();
    dto.baseId = base ? base->GetFormID() : 0;
    dto.gender = (base && base->GetSex() == RE::SEX::kFemale) ? 1 : 0;

    if (auto* race = actor->GetRace())
        dto.race = std::format("[Race <{} ({})>]", race->GetFullName(), FmtFormID(race->GetFormID()));

    if (base) {
        if (auto* vt = base->GetVoiceType())
            dto.voiceType = std::format("[VoiceType <{} ({})>]",
                vt->GetFormEditorID() ? vt->GetFormEditorID() : "", FmtFormID(vt->GetFormID()));
    }

    dto.isInCombat = actor->IsInCombat();
    dto.isEnemy    = player ? actor->IsHostileToActor(player) : false;

    if (auto* rel = RE::BGSRelationship::GetRelationship(actor, player))
        dto.relationshipRank = static_cast<int>(rel->level);

    if (auto* loc = actor->GetCurrentLocation())
        dto.location = loc->GetFullName();
    else if (auto* cell = actor->GetParentCell())
        dto.location = cell->GetFullName();

    if (auto* cal = RE::Calendar::GetSingleton())
        dto.time = static_cast<int>(cal->GetHour());

    return dto;
}

// ---------------------------------------------------------------------------
// WinHTTP POST
// ---------------------------------------------------------------------------
static bool PostGreeting(const GreetingRequestDTO& dto, std::string& outLine) {
    json body;
    body["base_id"]           = FmtFormID(dto.baseId);
    body["ref_id"]            = FmtFormID(dto.refId);
    body["name"]              = dto.name;
    body["gender"]            = dto.gender;
    body["race"]              = dto.race;
    body["voice_type"]        = dto.voiceType;
    body["is_in_combat"]      = dto.isInCombat;
    body["is_enemy"]          = dto.isEnemy;
    body["relationship_rank"] = dto.relationshipRank;
    body["location"]          = dto.location;
    body["time"]              = dto.time;
    std::string bodyStr = body.dump();

    HINTERNET session = WinHttpOpen(L"MantellaGreeting/1.0",
        WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return false;

    WinHttpSetTimeouts(session, 0, 500, g_config.GreetingTimeoutMs, g_config.GreetingTimeoutMs);

    std::wstring host = L"127.0.0.1";
    HINTERNET conn = WinHttpConnect(session, host.c_str(), static_cast<INTERNET_PORT>(g_config.HttpPort), 0);
    if (!conn) { WinHttpCloseHandle(session); return false; }

    HINTERNET req = WinHttpOpenRequest(conn, L"POST", L"/mantella_greeting",
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!req) { WinHttpCloseHandle(conn); WinHttpCloseHandle(session); return false; }

    std::wstring ct = L"Content-Type: application/json";
    WinHttpAddRequestHeaders(req, ct.c_str(), static_cast<DWORD>(-1L), WINHTTP_ADDREQ_FLAG_ADD);

    bool sent = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
        (LPVOID)bodyStr.c_str(), static_cast<DWORD>(bodyStr.size()),
        static_cast<DWORD>(bodyStr.size()), 0) && WinHttpReceiveResponse(req, nullptr);

    bool ok = false;
    if (sent) {
        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);

        if (statusCode == 200) {
            std::string resp;
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
                std::string chunk(avail, '\0');
                DWORD read = 0;
                WinHttpReadData(req, chunk.data(), avail, &read);
                resp.append(chunk.data(), read);
            }
            try {
                auto j = json::parse(resp);
                outLine = j.value("line_to_speak", "");
                ok = !outLine.empty();
            } catch (...) {}
        }
    }

    WinHttpCloseHandle(req);
    WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return ok;
}

// ---------------------------------------------------------------------------
// Dispatch SpeakGreetingLine via Papyrus VM (game thread task)
// ---------------------------------------------------------------------------
static void DispatchSpeakGreetingLine(RE::FormID actorID, std::string line, float waitSecs) {
    auto* actor = RE::TESDataHandler::GetSingleton()->LookupForm<RE::Actor>(actorID, "");
    if (!actor) {
        // FormID lookup without plugin name — use global lookup
        actor = RE::TESForm::LookupByID<RE::Actor>(actorID);
    }
    if (!actor) {
        logger::warn("DispatchSpeakGreetingLine: actor {:08X} not found", actorID);
        return;
    }

    auto* vm    = RE::BSScript::Internal::VirtualMachine::GetSingleton();
    auto* quest = RE::TESDataHandler::GetSingleton()->LookupForm<RE::TESQuest>(0x03D41A, "Mantella.esp");
    if (!vm || !quest) return;

    auto handle = vm->GetObjectHandlePolicy()->GetHandleForObject(quest->GetFormType(), quest);
    RE::BSTSmartPointer<RE::BSScript::Object> script;
    if (vm->FindBoundObject(handle, "MantellaConversation", script)) {
        auto args = RE::MakeFunctionArguments(actor, line, waitSecs);
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> cb;
        vm->DispatchMethodCall1(script, "SpeakGreetingLine", args, cb);
        logger::info("SpeakGreetingLine dispatched for {:08X}", actorID);
    } else {
        logger::error("MantellaConversation script not found");
    }
}

// ---------------------------------------------------------------------------
// SayTo hook
// ---------------------------------------------------------------------------
namespace Hooks {

struct SayToHook {
    using FuncType = void(RE::Actor*, RE::Actor*, RE::TESTopicInfo*, RE::TESTopicInfo*,
                          RE::TESObjectREFR*, bool);

    static void thunk(RE::Actor* a_this, RE::Actor* a_target, RE::TESTopicInfo* a_topic,
                      RE::TESTopicInfo* a_topicInfo, RE::TESObjectREFR* a_ref, bool a_headTracking) {
        // Always call original first
        func(a_this, a_target, a_topic, a_topicInfo, a_ref, a_headTracking);

        // Filter
        if (!a_this || !a_target || !a_topic) return;
        if (a_this->IsPlayerRef()) return;
        if (a_target != RE::PlayerCharacter::GetSingleton()) return;
        if (a_topic->data.type != RE::DIALOGUE_TYPE::kGreeting) return;
        if (IsConvRunning()) return;

        // Collect DTO on game thread
        GreetingRequestDTO dto = CollectDTO(a_this);
        RE::FormID actorID     = a_this->GetFormID();
        float waitSecs         = g_config.GreetingWaitSecs;

        logger::info("SayToHook: greeting from {} ({:08X})", dto.name, actorID);

        // Background thread: HTTP only, no RE access
        std::thread([dto = std::move(dto), actorID, waitSecs]() {
            std::string line;
            if (PostGreeting(dto, line)) {
                logger::info("SayToHook: got LLM line, dispatching");
                SKSE::GetTaskInterface()->AddTask([actorID, line = std::move(line), waitSecs]() {
                    DispatchSpeakGreetingLine(actorID, line, waitSecs);
                });
            } else {
                logger::info("SayToHook: HTTP failed/timeout, original already played");
            }
        }).detach();
    }

    static inline REL::Relocation<FuncType*> func;

    static void Install() {
        // RE::Character vtable — SE: 261916, AE: 268205; SayTo index: 0xA8
        // These IDs must be verified against Address Library before shipping.
        REL::Relocation<std::uintptr_t> vtbl{ RELOCATION_ID(261916, 268205) };
        func = vtbl.write_vfunc(0xA8, thunk);
        logger::info("SayToHook installed, vtable at {:x}", vtbl.address());
    }
};

}  // namespace Hooks

// ---------------------------------------------------------------------------
// SKSE entry
// ---------------------------------------------------------------------------
void OnDataLoaded() {
    auto* dh = RE::TESDataHandler::GetSingleton();
    if (!dh) return;
    s_participants = dh->LookupForm<RE::BGSListForm>(0xE4537, "Mantella.esp");
    if (!s_participants)
        logger::warn("Mantella participants list not found — conv guard disabled");

    // Read port from MCM if available (overrides INI)
    int mcmPort = MantellaPapyrusInterface::GetMantellaServerPort();
    if (mcmPort > 0) {
        g_config.HttpPort = mcmPort;
        logger::info("Port from MCM: {}", g_config.HttpPort);
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    SetupLog();
    LoadConfig();

    if (auto* msg = SKSE::GetMessagingInterface()) {
        msg->RegisterListener("SKSE", [](SKSE::MessagingInterface::Message* m) {
            if (m->type == SKSE::MessagingInterface::kDataLoaded) OnDataLoaded();
        });
    }

    Hooks::SayToHook::Install();
    return true;
}
