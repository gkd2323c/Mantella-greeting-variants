# 开发日志：Mantella Greeting Variants

本文档记录从需求分析到实现的完整开发过程，包括关键决策、踩坑记录和解决方案，供后续开发者参考。

---

## 背景

Skyrim NPC 的路过问候台词固定，玩家反复听到同样的话体验差。目标是利用 Mantella 现有的 LLM 框架，让问候更有情境感、更多样化。

整个项目分两个阶段：

- **阶段 A**：在主动对话的 system prompt 中追加指令，让 LLM 自然变化开场白
- **阶段 B**：拦截原版路过问候（ambient greeting），替换为 LLM 生成的台词

阶段 A 改动极小（两处各一行），阶段 B 是本项目的核心挑战。

---

## 阶段 A：Prompt 追加

**改动**：`Mantella/src/config/definitions/prompt_definitions.py`

在 Skyrim 单 NPC 和多 NPC prompt 模板的 `# Rules` 段末尾各追加一行：

```
When greeting the player for the first time in a conversation, vary your opening line naturally based on the current scene (time, location, weather, your mood). Avoid repeating the same greeting.
```

**注意**：`config.ini` 只在首次运行时生成默认值，已有安装需手动删除 `skyrim_prompt` 和 `skyrim_multi_npc_prompt` 两个键才能获得新默认值。

---

## 阶段 B：拦截路过问候

### 为什么需要 SKSE 插件

最初调研时发现，`Mantella-Spell` 的 Papyrus 脚本中没有"路过问候播放前"的可拦截事件：

- `MantellaVanillaDialogue.psc` 只暴露 `notifyConversationStart/End`、`notifyNpcAdded/Removed`
- `mantella-vanilla-dialogue` SKSE 插件 hook 的是 `ShowSubtitle`（玩家在对话菜单选台词的路径），不覆盖 ambient greeting
- Papyrus 的 `OnActivate`、`OnHit` 等事件均不覆盖 NPC 主动路过问候

**结论**：必须新建 CommonLibSSE-NG 插件，在 C++ 层拦截。

### Hook 点选择：Actor::SayTo

Skyrim 的 ambient greeting 由 AI 包（`ForceGreet` / `Greet` package）驱动，最终调用 `Actor::SayTo` 虚函数。这是最干净的拦截点：

- 虚函数 → 用 `write_vfunc` hook，无需 call-site offset
- 参数包含 `TESTopicInfo`，可通过 `data.type == kGreeting` 精确过滤
- 备选：`Actor::Say`（更上层）、`PackageDialogue::Run` call-site（更精确但需要 offset）

**待验证**：`RELOCATION_ID(261916, 268205)` 和 vtable index `0xA8` 为估算值，需对照 Address Library 确认。

---

## 关键设计决策

### 1. 不抑制原版问候

早期方案是：HTTP 成功才播 LLM 台词，失败则调用原版。

**问题**：`/mantella_greeting` 需要完成 LLM 调用 + TTS 生成 + 文件拷贝，实测 2–10 秒。如果抑制原版等待 HTTP，超时会导致静默失败（NPC 嘴动但无声）。

**最终方案**：hook 触发后立即调用原版 `SayTo`（始终执行），HTTP 成功后再通过 Papyrus 链路播出 LLM 台词。两者都播，LLM 台词在原版结束后紧接播出。

### 2. 线程安全：GreetingRequestDTO

CommonLibSSE-NG 的 RE 对象（`Actor*`、`TESForm*` 等）只能在游戏主线程访问。后台线程做 HTTP 请求，不能持有任何 RE 指针。

**解决方案**：定义 `GreetingRequestDTO`（纯值类型 struct），在 hook 触发时（游戏线程）收集所有需要的字段，只将 DTO 传给后台线程。

```cpp
struct GreetingRequestDTO {
    std::string name, race, voiceType, location;
    uint32_t    baseId, refId;
    int         gender, relationshipRank, time;
    bool        isInCombat, isEnemy;
};
```

后台线程完成 HTTP 后，通过 `SKSE::GetTaskInterface()->AddTask()` 将结果回传游戏线程，再做 Papyrus dispatch。

### 3. JSON 序列化用 nlohmann/json

早期方案是手动拼接 JSON 字符串。

**问题**：NPC 名字、地点名可能包含引号、反斜杠等特殊字符，手动拼接会产生非法 JSON。

**解决方案**：复用 `mantella-vanilla-dialogue` 已经 vendored 的 `json.h`（nlohmann/json），直接 `body["name"] = dto.name` 即可安全序列化。

### 4. 语音播放链路

早期方案是直接调用 `BSAudioManager::BuildSoundDataFromEditorID` 播放 WAV 文件。

**问题**：没有本地证据证明该 API 接受 raw voice-file 路径；且绕过了 Mantella 现有的字幕注入机制。

**解决方案**：在 `MantellaConversation.psc` 新增 `SpeakGreetingLine(Actor, string, float)` wrapper，复用已验证的播放链路：

```papyrus
function SpeakGreetingLine(Actor akSpeaker, string asLine, float afWait)
    Utility.Wait(afWait)  ; 等待原版问候结束
    VoiceType orgVoice = SKSE_HTTP.GetVoiceType(akSpeaker)
    SKSE_HTTP.SetVoiceType(akSpeaker, MantellaVoice00)
    MantellaSubtitles.SetInjectTopicAndSubtitleForSpeaker(akSpeaker, MantellaDialogueLine1, asLine)
    akSpeaker.Say(MantellaDialogueLine1)
    SKSE_HTTP.SetVoiceType(akSpeaker, orgVoice)
endFunction
```

从 C++ 通过 Papyrus VM dispatch 调用，复用 `MantellaPapyrusInterface::AddMantellaEvent` 的模式。

### 5. 等待时长：INI 配置 + C++ 传参

`IsSpeaking()` 在本地 Papyrus 编译头中不存在，无法轮询等待原版问候结束。

**解决方案**：`Utility.Wait(afWait)` 固定等待，时长由 C++ 从 INI `GreetingWaitSecs`（默认 3.0）读取后作为第三参数传入。这是 best-effort 方案，ambient greeting 通常 1–3 秒。

### 6. HTTP 超时

连接超时 500ms（快速失败），读取超时通过 INI `GreetingTimeoutMs`（默认 10000ms）配置。

```cpp
WinHttpSetTimeouts(session, 0, 500, config.GreetingTimeoutMs, config.GreetingTimeoutMs);
```

---

## 踩坑记录

| 问题 | 原因 | 解决 |
|------|------|------|
| `mv Mantella` 报 Permission denied | `Mantella` 是独立 git 仓库，不能跨仓库 mv | 用 git submodule |
| `git submodule add Mantella-Spell` 报文件名过长 | Windows 默认路径长度限制 260 字符，Spriggit 数据文件名极长 | `git config --global core.longpaths true` |
| `Mantella-greeting-variants` 的 `.gitmodules` 出现在父目录 | 该目录是父仓库 `Skyrim-Automod-Toolkit` 的子目录，不是独立仓库 | `git init` 初始化为独立仓库，父仓库 `git rm --cached -f` 解除追踪 |
| `gh` 命令无法连接 GitHub | `gh` 不读取 git proxy 配置 | 用 `HTTPS_PROXY=http://127.0.0.1:7897 gh ...` |
| `mantella-vanilla-dialogue` 被 git 警告为 embedded repo | 该目录本身是 git 仓库，直接 `git add` 会丢失内容 | `git submodule add` 转为 submodule |

---

## 项目结构说明

```
Mantella-greeting-variants/
├── Mantella/                  # Python 服务端（submodule）
│   └── src/http/routes/
│       ├── greeting_route.py  # POST /mantella_greeting 端点
│       └── character_loader.py# 角色富化 helper
├── Mantella-Spell/            # Papyrus 脚本 + ESP（submodule）
│   └── Scripts/Source/
│       └── MantellaConversation.psc  # 新增 SpeakGreetingLine
├── mantella-greeting/         # 新建 SKSE 插件（本项目核心）
│   └── plugin.cpp             # SayTo hook + WinHTTP + Papyrus dispatch
└── mantella-vanilla-dialogue/ # 参考插件（submodule，只读参考）
```

---

## 验证清单

- [ ] `cmake --preset release` 编译无错误
- [ ] 游戏启动，`SKSE/Logs/MantellaGreeting.log` 出现 `SayToHook installed` + vtable 地址
- [ ] 对照 Address Library 确认 `RELOCATION_ID(261916, 268205)` 和 index `0xA8`
- [ ] 走过 NPC，log 出现 hook 触发记录，原版问候正常播放
- [ ] 启动 Python 服务，走过 NPC → 原版问候后紧接播出 LLM 台词
- [ ] 关闭 Python 服务，走过 NPC → 只播原版，无静默失败
- [ ] 主动对话进行中走过另一 NPC → hook 触发但不发 HTTP（`IsConvRunning()` 为 true）
