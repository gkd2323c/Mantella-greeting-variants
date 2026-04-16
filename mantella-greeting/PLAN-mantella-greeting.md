# MantellaGreeting SKSE 插件 — 阶段 B-Papyrus 实现计划

## Context

阶段 A（prompt_definitions.py）和阶段 B Python 端（greeting_route.py、character_loader.py、main.py）已完成并通过测试。

阶段 B-Papyrus 目标：新建独立 CommonLibSSE-NG 插件 `MantellaGreeting`，hook `Actor::SayTo` 虚函数，在 NPC 路过玩家触发 ambient greeting 时拦截原版台词，异步调用 `POST /mantella_greeting`，播放 LLM 生成的语音。

参考项目：`mantella-vanilla-dialogue/`（同目录，结构完全复用）

---

## 项目位置

```
Skyrim-Automod-Toolkit/mantella-greeting/
```

---

## 文件清单

```
mantella-greeting/
├── CMakeLists.txt          ← 新建
├── CMakePresets.json       ← 从 mantella-vanilla-dialogue 复制
├── vcpkg.json              ← 新建
├── vcpkg-configuration.json← 从 mantella-vanilla-dialogue 复制
├── .clang-format           ← 从 mantella-vanilla-dialogue 复制
├── PCH.h                   ← 新建（在现有基础上增加 thread/atomic）
├── logger.h                ← 从 mantella-vanilla-dialogue 复制
├── ini.h / ini.c           ← 从 mantella-vanilla-dialogue 复制
└── plugin.cpp              ← 新建
```

---

## CMakeLists.txt

与现有插件相同，三处差异：`project(MantellaGreeting)`、`SOURCES plugin.cpp ini.c`、新增 `target_link_libraries(... winhttp)`。

```cmake
cmake_minimum_required(VERSION 3.21)
project(MantellaGreeting VERSION 0.0.1 LANGUAGES CXX)

if(DEFINED ENV{SKYRIM_FOLDER} AND IS_DIRECTORY "$ENV{SKYRIM_FOLDER}/Data")
    set(OUTPUT_FOLDER "$ENV{SKYRIM_FOLDER}/Data")
endif()
if(DEFINED ENV{SKYRIM_MODS_FOLDER} AND IS_DIRECTORY "$ENV{SKYRIM_MODS_FOLDER}")
    set(OUTPUT_FOLDER "$ENV{SKYRIM_MODS_FOLDER}/${PROJECT_NAME}")
endif()

find_package(CommonLibSSE CONFIG REQUIRED)
add_commonlibsse_plugin(${PROJECT_NAME} SOURCES plugin.cpp ini.c)
target_compile_features(${PROJECT_NAME} PRIVATE cxx_std_23)
target_precompile_headers(${PROJECT_NAME} PRIVATE PCH.h)
target_link_libraries(${PROJECT_NAME} PRIVATE winhttp)

if(DEFINED OUTPUT_FOLDER)
    set(DLL_FOLDER "${OUTPUT_FOLDER}/SKSE/Plugins")
    add_custom_command(TARGET "${PROJECT_NAME}" POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${DLL_FOLDER}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:${PROJECT_NAME}>" "${DLL_FOLDER}/$<TARGET_FILE_NAME:${PROJECT_NAME}>"
        VERBATIM)
endif()
```

---

## vcpkg.json

```json
{
    "name": "mantella-greeting",
    "version-string": "1.0.0",
    "dependencies": ["commonlibsse-ng"]
}
```

---

## plugin.cpp 结构

### Config（端口）

用 `MantellaPapyrusInterface::GetMantellaServerPort()` 模式读取 MCM `HttpPort` 属性（`kDataLoaded` 后调用）。

### ConvGuard

复用 `BGSListForm` 检查（FormID `0xE4537` in `Mantella.esp`，与 mantella-vanilla-dialogue 相同）：

```cpp
bool IsConvRunning() {
    auto* forms = s_participants->scriptAddedTempForms;
    return forms && !forms->empty();
}
```

### Hook 安装（需先做 POC 验证）

`Actor::SayTo` 是虚函数，计划用 `write_vfunc`，但 RELOCATION_ID 和 vtable index **必须在实现前验证**。

**验证步骤（POC，实现前必做）：**

1. 在 CommonLibSSE-NG 本地安装中搜索 `SayTo` 签名：
   
   ```
   grep -r "SayTo" $VCPKG_ROOT/installed/x64-windows-static-md/include/RE/
   ```
2. 找到 `RE::Actor::SayTo` 或 `RE::Character::SayTo` 的虚函数声明，确认 vtable index
3. 用 Address Library 数据库（`versionlibdb.bin`）或 [https://www.nexusmods.com/skyrimspecialedition/mods/32444](https://www.nexusmods.com/skyrimspecialedition/mods/32444) 查 `Character` vtable 的 RELOCATION_ID
4. 编写最小 POC（仅 log，不抑制），确认 hook 触发后再进入完整实现

**当前已知（待验证）：**

```cpp
// 以下常量为估算值，实现前必须对照 Address Library 确认
REL::Relocation<std::uintptr_t> vtbl{ RELOCATION_ID(261916, 268205) }; // 待验证
SayToHook::func = vtbl.write_vfunc(0xA8, SayToHook::thunk);            // 0xA8 待验证
logger::info("Character vtable at {:x}", vtbl.address());
```

**备选 hook 点（若 SayTo vtable hook 不可行）：**

- `Actor::Say(topic, topicInfo, ref, headTracking)` — 同为虚函数，更上层
- `PackageDialogue::Run` call-site hook — 更精确但需要 call-site offset

### 过滤条件（全部满足才拦截）

1. `!a_this->IsPlayerRef()`
2. `a_target == RE::PlayerCharacter::GetSingleton()`
3. `a_topic->data.type == RE::DIALOGUE_TYPE::kGreeting`
4. `!IsConvRunning()`

不满足 → `func(a_this, a_target, a_topic, a_topicInfo, a_ref, a_headTracking)`

### 线程模型

原版 `SayTo` **始终立即调用**，不抑制。HTTP 成功后，LLM 台词 best-effort 播出（见语音播放节）。

**所有 RE 对象访问必须在游戏线程完成**，hook 触发时先收集完整 DTO，再将纯值类型 DTO 传给后台线程：

```
游戏线程:  hook 触发
           → 调用原版 func(...)
           → 收集 GreetingRequestDTO（读所有 RE 字段，见下节）
           → detach 后台线程（只传 DTO，无 RE 指针）
后台线程:  WinHTTP POST（connectTimeout=500ms，readTimeout=GreetingTimeoutMs）
           ├─ 成功 → AddTask(actorID, lineToSpeak)
           └─ 失败/超时 → 静默丢弃（原版已播）
游戏线程(task): LookupByID<RE::Actor>(actorID) → Papyrus VM 调用 SpeakGreetingLine
```

跨线程传递：`GreetingRequestDTO`（纯 `std::string`/`int`/`bool` 字段）+ 成功后的 `actorID`（`RE::FormID`）和 `lineToSpeak`（`std::string`）。**后台线程不访问任何 RE 对象。**

### WinHTTP POST

超时预算：`/mantella_greeting` 路由需完成 LLM 调用 + TTS 生成 + 文件拷贝，实测通常 2–10 秒。500ms 会导致几乎总是回退，**不可用作默认值**。

方案：超时设为可配置（INI `GreetingTimeoutMs`，默认 `10000`），连接超时保持 500ms（快速失败），读取超时跟随配置值：

```cpp
int connectTimeout = 500;
int readTimeout = config.GreetingTimeoutMs; // 默认 10000
WinHttpSetTimeouts(session, 0, connectTimeout, readTimeout, readTimeout);
```

同时，**不抑制原版直到 HTTP 成功**：hook 触发后先让原版 `SayTo` 正常执行，HTTP 成功后再用 Papyrus 链路播放 LLM 台词（两者都播，LLM 台词在原版台词结束后紧接播出）。这样即使超时也不会静默失败。

### 请求体 JSON 字段提取与序列化

**所有字段在游戏线程（hook 内）收集为 `GreetingRequestDTO`（纯值类型结构体），后台线程只读 DTO，不访问 RE 对象。**

```cpp
struct GreetingRequestDTO {
    std::string name, race, voiceType, location;
    uint32_t baseId, refId;
    int gender, relationshipRank, time;
    bool isInCombat, isEnemy;
};
```

序列化使用 `json.h`（nlohmann/json，从 `mantella-vanilla-dialogue` 复制）：

```cpp
// 游戏线程内收集：
GreetingRequestDTO dto;
dto.name     = actor->GetDisplayFullName();
dto.baseId   = actor->GetActorBase()->GetFormID();
dto.refId    = actor->GetFormID();
// ... 其余字段同理，全在游戏线程完成
```

| 字段                | CommonLibSSE-NG API（游戏线程）                                       |
| ----------------- | --------------------------------------------------------------- |
| base_id           | `actor->GetActorBase()->GetFormID()` → 6位十六进制                   |
| ref_id            | `actor->GetFormID()`                                            |
| name              | `actor->GetDisplayFullName()`                                   |
| gender            | `actor->GetActorBase()->GetSex()` → 0/1                         |
| race              | `"[Race <" + race->GetFullName() + " (" + fmtID + ")>]"`        |
| voice_type        | `"[VoiceType <" + vt->GetFormEditorID() + " (" + fmtID + ")>]"` |
| is_in_combat      | `actor->IsInCombat()`                                           |
| is_enemy          | `actor->IsHostileToActor(player)`                               |
| relationship_rank | `BGSRelationship::GetRelationship(actor, player)->level` 或 0    |
| location          | `actor->GetCurrentLocation()->GetFullName()` 或 cell fallback    |
| time              | `(int)RE::Calendar::GetSingleton()->GetHour()`                  |

### 语音播放

**已验证链路（MantellaConversation.psc:304-310, 355-357）：**

```papyrus
SKSE_HTTP.SetVoiceType(speaker, MantellaVoice00)
MantellaSubtitles.SetInjectTopicAndSubtitleForSpeaker(actor, MantellaDialogueLine1, line)
actor.Say(MantellaDialogueLine1)
SKSE_HTTP.SetVoiceType(speaker, orgVoice)
```

**方案：在 Mantella-Spell 新增 Papyrus wrapper，从 C++ 调用**

在 `MantellaConversation.psc` 新增：

```papyrus
function SpeakGreetingLine(Actor akSpeaker, string asLine, float afWait)
    ; IsSpeaking() 在本地编译头中不存在，IsInDialogueWithPlayer() 不覆盖 ambient greeting
    ; afWait 由 C++ 从 INI GreetingWaitSecs 读取后传入（默认 3.0）
    Utility.Wait(afWait)
    VoiceType orgVoice = SKSE_HTTP.GetVoiceType(akSpeaker)
    SKSE_HTTP.SetVoiceType(akSpeaker, MantellaVoice00)
    MantellaSubtitles.SetInjectTopicAndSubtitleForSpeaker(akSpeaker, MantellaDialogueLine1, asLine)
    akSpeaker.Say(MantellaDialogueLine1)
    SKSE_HTTP.SetVoiceType(akSpeaker, orgVoice)
endFunction
```

等待时长通过 INI `GreetingWaitSecs`（默认 `3.0`）配置，由 C++ 读取后作为第三参数传入。

从 C++ 调用（复用 `MantellaPapyrusInterface::AddMantellaEvent` 模式）：

```cpp
// FormID 0x03D41A 已由 MantellaPapyrusInterface.h:16 和
// Spriggit_data/Quests/MantellaConversation - 03D41A_Mantella.esp.yaml 确认
auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
auto* quest = RE::TESDataHandler::GetSingleton()->LookupForm<RE::TESQuest>(0x03D41A, "Mantella.esp");
auto handle = vm->GetObjectHandlePolicy()->GetHandleForObject(quest->GetFormType(), quest);
RE::BSTSmartPointer<RE::BSScript::Object> script;
if (vm->FindBoundObject(handle, "MantellaConversation", script)) {
    float waitSecs = static_cast<float>(config.GreetingWaitSecs); // INI 默认 3.0
    auto args = RE::MakeFunctionArguments(actor, lineToSpeak, waitSecs);
    RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> cb;
    vm->DispatchMethodCall1(script, "SpeakGreetingLine", args, cb);
}
```

**实现前必做：** 在 `Mantella-Spell/Scripts/Source/MantellaConversation.psc` 新增 `SpeakGreetingLine`，重新编译 Papyrus 脚本。

---

## 验证步骤

1. `cmake --preset release` 编译无错误
2. `MantellaGreeting.dll` 放入 `Data/SKSE/Plugins/`
3. 启动游戏，检查 `SKSE/Logs/MantellaGreeting.log`：`SayToHook installed` + vtable 地址
4. 走过 NPC，log 出现 hook 触发记录，原版问候正常播放
5. 启动 Mantella Python 服务，走过 NPC → 原版问候播放后紧接播出 LLM 台词
6. 关闭 Python 服务，走过 NPC → 只播原版问候，无静默失败
7. 主动对话进行中走过另一 NPC → hook 触发但不发 HTTP（`IsConvRunning()` 为 true）

---

## 执行顺序

1. 创建目录，复制共享文件
2. 写 `CMakeLists.txt`、`vcpkg.json`、`PCH.h`
3. 写 `plugin.cpp`
4. 编译验证
5. 游戏内测试


